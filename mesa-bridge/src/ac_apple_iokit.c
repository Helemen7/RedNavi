// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors

/*
 * ac_apple_iokit: Mesa's ac_drm_* layer over the RedNavi user client.
 *
 * Written for the Mesa fork that RADV runs on macOS through (docs/M5_MESA_BUILD.md), where it takes the place of ac_linux_drm.c: every function below has the signature
 * of its namesake in src/amd/common/ac_linux_drm.h and does what the DRM ioctl does, with one IOConnectCallStructMethod to the kext (RedNavi/rn_uapi.h) in between.
 * Mesa is MIT licensed and so is this file when it lives in that tree; in the RedNavi repository it is under the licence of the project.
 *
 * What the kext does not have yet, and what that means here:
 *   - memory is wired host memory for every domain (VRAM requests are served from it): up to 1 GB per buffer, 2 GB in all (the kext's boot-arg rednavi_bo_budget_mb), 1024 buffers per connection;
 *   - one compute queue: every context shares it and its sequence numbers; graphics and SDMA submits are refused;
 *   - a command buffer must lie in the lower half of the address space (a command buffer in the upper half hangs the queue); only 32-bit buffers get upper-half addresses;
 *   - no external handles (dma-buf, sync files, opaque fds), no user queues, no sensors, no timestamp.
 */
#include "ac_apple_iokit.h"
#if __has_include("ac_gpu_info.h")
#include "ac_gpu_info.h"
#define RN_BRIDGE_IN_MESA 1
#endif

#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <dlfcn.h>
#include <errno.h>
#include <execinfo.h>
#include <fcntl.h>
#include <libproc.h>
#include <unistd.h>
#include <mach/mach.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <time.h>

#define RN_HANG_RESET_MS 7000u                                /* no progress of a queue for this long inside one wait: reset it (the kext's own hang time is 8 s) */
#define RN_HANG_SLICE_MS 1000u
#define RN_TRACE_FRAMES 10
#define RN_WAIT_SLICE_MS 5000u                                /* the kext waits at most 10 s per call; longer waits are made of slices */

#ifndef MIN2
#define MIN2(a, b) ((a) < (b) ? (a) : (b))
#endif

struct amdgpu_bo {
   uint32_t handle;
   uint32_t placement;                                        /* what the kext gave: 0 host memory, RN_BO_VRAM device-local, RN_BO_VRAM_VISIBLE CPU-visible VRAM */
   uint64_t size;
   void *cpu;
   mach_vm_size_t cpu_len;
   uint32_t refs;
};

struct vamgr_seg {
   uint64_t base, size;
};

struct vamgr {
   struct vamgr_seg *free_list;                               /* sorted by base, no two adjacent */
   uint32_t n, cap;
   uint64_t start, end;
};

struct amdgpu_va {
   struct ac_drm_device *dev;
   struct vamgr *mgr;
   uint64_t base, size;
};

/* RN_BRIDGE_TRACE=1: who mapped and who unmapped a range, for the fault report */
struct rn_trace {
   void *frame[RN_TRACE_FRAMES];
   int n;
};

struct ac_drm_device {
   io_connect_t conn;
   struct rn_uc_info info;
   struct drm_amdgpu_info_device dev_info;
   pthread_mutex_t lock;
   struct vamgr low, high32;
   struct amdgpu_bo **bos;                                    /* indexed by the kext's buffer handle, 1 to info.bo_limit */
   uint32_t nbos;
   uint32_t next_ctx;
   struct { uint32_t handle; uint64_t va, offset, size, when; struct rn_trace by; } maps[4096];   /* what is mapped where, for RN_BRIDGE_DUMP and the fault report */
   uint32_t nmaps;
   int refs;                                                  /* the device and every clone of its sync provider (vk_device keeps one past the winsys) */
   void *scan_cpu[6];                                         /* the display surfaces (0..2 = Pipe 0, 3..5 = Pipe 1), once rn_bridge_scanout mapped them */
   size_t scan_len[6];
   int scan_index[6];
   uint32_t scan1_width, scan1_height, scan1_pitch;
   struct util_sync_provider sync;
   struct { uint32_t handle; uint64_t va, size, mapped, when; struct rn_trace map_by, unmap_by; } unmapped[256];  /* the last ranges unmapped, for the hang report */
   uint32_t nunmapped;
   uint32_t last_seq[3];                                      /* the last sequence this device submitted to the compute (0), graphics (1) and VCN (2) queue, for the hang check */
   uint64_t submitted_at[3][64];                              /* when sequence n of a queue was submitted, at n % 64 */
   int trace;                                                 /* RN_BRIDGE_TRACE */
   int has_share;                                             /* UAPI v12 BO export/import and share registry */
};

/* The display geometry as the last opened device saw it. RADV opens a device to probe the physical device and closes it again before the logical device exists, but the surface
 * queries of a swapchain come in between. */
static struct { uint32_t width, height, pitch, surfaces; } display_info;
static struct ac_drm_device *last_dev;                        /* the device the scanout helper below works on: the process has one Vulkan device */

#ifdef RN_BRIDGE_IN_MESA
int ac_drm_query_pci_bus_info(ac_drm_device *dev, struct radeon_info *info)
{
   (void)dev;
   /* the kext does not publish the PCI location yet (the Linux run had 0000:03:00.0) */
   info->pci.domain = 0;
   info->pci.bus = 3;
   info->pci.dev = 0;
   info->pci.func = 0;
   return 0;
}

void ac_drm_query_has_vm_always_valid(ac_drm_device *dev, struct radeon_info *info)
{
   (void)dev;
   info->has_vm_always_valid = true;
}
#endif

int ac_apple_pci_bus_info(ac_drm_device *dev, uint16_t *domain, uint8_t *bus, uint8_t *device, uint8_t *function);
int ac_apple_pci_bus_info(ac_drm_device *dev, uint16_t *domain, uint8_t *bus, uint8_t *device, uint8_t *function)
{
   (void)dev;
   *domain = 0;
   *bus = 3;
   *device = 0;
   *function = 0;
   return 0;
}

/* ---------------------------------------------------------------------------------------------------------------------------------------------- errors, time */

static int errno_of(IOReturn kr)
{
   switch (kr) {
   case kIOReturnSuccess: return 0;
   case kIOReturnBadArgument: return -EINVAL;
   case kIOReturnTimeout: return -ETIME;
   case kIOReturnNoResources: case kIOReturnNoMemory: return -ENOMEM;
   case kIOReturnNoSpace: return -ENOSPC;
   case kIOReturnBusy: return -EBUSY;
   case kIOReturnUnsupported: return -EOPNOTSUPP;
   case kIOReturnNotPrivileged: return -EPERM;
   case kIOReturnNotReady: return -EAGAIN;
   default: return -EIO;
   }
}

static uint64_t now_ns(void)
{
   struct timespec ts;
   clock_gettime(CLOCK_MONOTONIC, &ts);
   return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static int call(struct ac_drm_device *dev, uint32_t selector, const void *in, size_t in_size, void *out, size_t out_size)
{
   size_t n = out_size;
   kern_return_t kr = IOConnectCallStructMethod(dev->conn, selector, in, in_size, out, out ? &n : NULL);
   if (kr != KERN_SUCCESS && getenv("RN_BRIDGE_DEBUG"))
      fprintf(stderr, "rn-bridge: selector %u returned 0x%x (errno %d)\n", selector, kr, errno_of(kr));
   /* Callers that stand in for a DRM ioctl are read as libdrm's are: Mesa's vk_drm_syncobj tells a timeout from a failure by errno == ETIME, not
    * by the return value. Without errno a fence poll on unfinished work (vkGetFenceStatus) came back as VK_ERROR_UNKNOWN. */
   const int r = errno_of(kr);
   if (r)
      errno = -r;
   return r;
}

/* ---------------------------------------------------------------------------------------------------------------------------------------------- virtual addresses */

/* The kernel does not hand out addresses (the user does, DRM_AMDGPU_GEM_VA maps at an address given), libdrm keeps a manager per range in user space. Same here: a sorted list of free segments. */
static void vamgr_init(struct vamgr *m, uint64_t start, uint64_t end)
{
   m->start = start;
   m->end = end;
   m->n = 1;
   m->cap = 16;
   m->free_list = calloc(m->cap, sizeof(*m->free_list));
   m->free_list[0].base = start;
   m->free_list[0].size = end - start;
}

static int vamgr_alloc(struct vamgr *m, uint64_t size, uint64_t align, uint64_t required, uint64_t *out)
{
   if (align == 0)
      align = 1;
   for (uint32_t i = 0; i < m->n; i++) {
      struct vamgr_seg *s = &m->free_list[i];
      uint64_t base = required ? required : (s->base + align - 1) / align * align;
      if (base < s->base || base + size > s->base + s->size || base + size < base)
         continue;
      uint64_t head = base - s->base, tail = s->base + s->size - (base + size);
      if (head && tail) {                                      /* split: the tail becomes a new segment */
         if (m->n == m->cap) {
            m->cap *= 2;
            m->free_list = realloc(m->free_list, m->cap * sizeof(*m->free_list));
            s = &m->free_list[i];
         }
         memmove(&m->free_list[i + 2], &m->free_list[i + 1], (m->n - i - 1) * sizeof(*m->free_list));
         m->free_list[i + 1].base = base + size;
         m->free_list[i + 1].size = tail;
         s->size = head;
         m->n++;
      } else if (head) {
         s->size = head;
      } else if (tail) {
         s->base = base + size;
         s->size = tail;
      } else {
         memmove(s, s + 1, (m->n - i - 1) * sizeof(*s));
         m->n--;
      }
      *out = base;
      return 0;
   }
   return -ENOMEM;
}

static void vamgr_free(struct vamgr *m, uint64_t base, uint64_t size)
{
   uint32_t i = 0;
   while (i < m->n && m->free_list[i].base < base)
      i++;
   int merge_prev = i > 0 && m->free_list[i - 1].base + m->free_list[i - 1].size == base;
   int merge_next = i < m->n && base + size == m->free_list[i].base;
   if (merge_prev && merge_next) {
      m->free_list[i - 1].size += size + m->free_list[i].size;
      memmove(&m->free_list[i], &m->free_list[i + 1], (m->n - i - 1) * sizeof(*m->free_list));
      m->n--;
   } else if (merge_prev) {
      m->free_list[i - 1].size += size;
   } else if (merge_next) {
      m->free_list[i].base = base;
      m->free_list[i].size += size;
   } else {
      if (m->n == m->cap) {
         m->cap *= 2;
         m->free_list = realloc(m->free_list, m->cap * sizeof(*m->free_list));
      }
      memmove(&m->free_list[i + 1], &m->free_list[i], (m->n - i) * sizeof(*m->free_list));
      m->free_list[i].base = base;
      m->free_list[i].size = size;
      m->n++;
   }
}

/* ---------------------------------------------------------------------------------------------------------------------------------------------- sync provider */

#define PROVIDER_DEV(p) ((struct ac_drm_device *)((char *)(p) - offsetof(struct ac_drm_device, sync)))

/* Hang check of a long wait. The kext resets a stuck queue only when one of its wait calls sees no progress for its whole hang time (8 s), and the waits here are
 * slices: a hung queue was never reset and every client of the card (WindowServer too) stayed blocked until a reboot. So a wait that goes on looks at the fence word of
 * each queue this device has work on (a wait for its last sequence with no timeout) between slices, and when the word has not moved for RN_HANG_RESET_MS while that work is
 * not done, it asks the kext to reset that queue: the work in flight is reported lost and the queue runs again. */
static void trace_take(struct ac_drm_device *dev, struct rn_trace *t)
{
   t->n = dev->trace ? backtrace(t->frame, RN_TRACE_FRAMES) : 0;
}

static void trace_print(const char *what, const struct rn_trace *t)
{
   for (int i = 1; i < t->n; i++) {                            /* frame 0 is trace_take's caller inside this file */
      Dl_info d;
      if (dladdr(t->frame[i], &d) && d.dli_fname) {
         const char *file = strrchr(d.dli_fname, '/');
         fprintf(stderr, "rn bridge:       %s %s %s+0x%lx (image offset 0x%lx)\n", what, file ? file + 1 : d.dli_fname, d.dli_sname ? d.dli_sname : "?",
                 d.dli_saddr ? (unsigned long)((char *)t->frame[i] - (char *)d.dli_saddr) : 0, (unsigned long)((char *)t->frame[i] - (char *)d.dli_fbase));
      }
   }
}

/* What the card's VM fault latch holds (the first fault since it was cleared, of any process), and what this device has mapped at that address or unmapped there lately:
 * a hang that comes with a fault in this process's own range is a read of an address nothing is mapped at (with retry faults the wave waits for the page forever). */
static void fault_report(struct ac_drm_device *dev)
{
   struct rn_uc_diag_req req = {RN_UC_DIAG_CLEAR_FAULT, 0};
   struct rn_uc_diag d;
   if (call(dev, RN_UC_DIAG, &req, sizeof(req), &d, sizeof(d)))
      return;
   const uint64_t va = ((uint64_t)d.fault_addr_hi << 44) | ((uint64_t)d.fault_addr_lo << 12);
   fprintf(stderr, "rn bridge: VM fault status 0x%x: VMID %u, client 0x%x, %s, permission bits 0x%x, page 0x%llx; gfx rptr 0x%x wptr 0x%x\n", d.fault_status,
           (d.fault_status >> 20) & 0xf, (d.fault_status >> 9) & 0x1ff, (d.fault_status >> 18) & 1 ? "write" : "read", (d.fault_status >> 4) & 0xf,
           (unsigned long long)va, d.gfx_rptr, d.gfx_wptr);
   if (d.flush_failures)
      fprintf(stderr, "rn bridge:   %u TLB flushes without acknowledge since boot (last acknowledge 0x%x)\n", d.flush_failures, d.flush_last_ack);
   if (!d.fault_status)
      return;
   pthread_mutex_lock(&dev->lock);
   const uint64_t now = now_ns();
   int hit = 0;
   for (uint32_t i = 0; i < dev->nmaps; i++) {
      const uint64_t b = dev->maps[i].va, e = b + dev->maps[i].size;
      if (va + 0x10000 > b && va < e + 0x10000) {
         fprintf(stderr, "rn bridge:   mapped 0x%llx-0x%llx handle %u, %.1f ms ago%s\n", (unsigned long long)b, (unsigned long long)e, dev->maps[i].handle,
                 (now - dev->maps[i].when) / 1e6, va >= b && va < e ? " (holds the page)" : "");
         if (va >= b && va < e)
            trace_print("map", &dev->maps[i].by);
         hit = 1;
      }
   }
   const uint32_t n = dev->nunmapped < 256 ? dev->nunmapped : 256;
   for (uint32_t j = 0; j < n; j++) {
      const uint32_t k = (dev->nunmapped - 1 - j) % 256;
      const uint64_t b = dev->unmapped[k].va, e = b + dev->unmapped[k].size;
      if (va >= b && va < e) {
         fprintf(stderr, "rn bridge:   unmapped %.1f ms ago (mapped %.1f ms ago): 0x%llx-0x%llx handle %u\n", (now - dev->unmapped[k].when) / 1e6, (now - dev->unmapped[k].mapped) / 1e6,
                 (unsigned long long)b, (unsigned long long)e, dev->unmapped[k].handle);
         trace_print("map", &dev->unmapped[k].map_by);
         trace_print("unmap", &dev->unmapped[k].unmap_by);
         hit = 1;
      }
   }
   if (!hit)
      fprintf(stderr, "rn bridge:   nothing of this process is mapped near that page (%u mappings, %u unmaps)\n", dev->nmaps, dev->nunmapped);
   pthread_mutex_unlock(&dev->lock);
}

/* The queue a sequence number belongs to: bit 31 clear compute (0), 10 graphics (1), 11 the VCN (2). */
static inline uint32_t seq_ring(uint32_t seq) { return seq >> 31 ? ((seq >> 30) & 1 ? 2u : 1u) : 0u; }

struct hang_watch { uint32_t word[2]; uint64_t since[2]; int seen[2], reset[2]; };
static void hang_check(struct ac_drm_device *dev, struct hang_watch *w)
{
   for (uint32_t q = 0; q < 2; q++) {
      const uint32_t seq = __atomic_load_n(&dev->last_seq[q], __ATOMIC_RELAXED);
      if (!seq || w->reset[q])
         continue;
      struct rn_uc_wait_seq in = {seq, 0};
      struct rn_uc_wait_seq_result out;
      if (call(dev, RN_UC_WAIT_SEQ, &in, sizeof(in), &out, sizeof(out)) || out.reached) {
         w->seen[q] = 0;
         continue;
      }
      const uint64_t now = now_ns();
      if (!w->seen[q] || out.signaled != w->word[q]) {
         w->word[q] = out.signaled;
         w->since[q] = now;
         w->seen[q] = 1;
         continue;
      }
      if (now - w->since[q] < (uint64_t)RN_HANG_RESET_MS * 1000000)
         continue;
      const uint64_t at = __atomic_load_n(&dev->submitted_at[q][(out.signaled + 1) % 64], __ATOMIC_RELAXED);
      fprintf(stderr, "rn bridge: the first unfinished sequence 0x%x was submitted %.1f ms ago\n", out.signaled + 1, at ? (now - at) / 1e6 : -1.0);
      fault_report(dev);
      uint32_t which = q;
      struct rn_uc_reset_result rr;
      memset(&rr, 0, sizeof(rr));
      int rc = call(dev, RN_UC_QUEUE_RESET, &which, sizeof(which), &rr, sizeof(rr));
      fprintf(stderr, "rn bridge: %s queue made no progress for %u ms (fence word 0x%x, waiting for 0x%x): reset -> %d, status %u, resets %u\n",
              q ? "graphics" : "compute", RN_HANG_RESET_MS, out.signaled, seq, rc, rr.status, rr.resets);
      w->reset[q] = 1;
   }
}

/* DRM's syncobj wait takes an absolute CLOCK_MONOTONIC deadline in nanoseconds; the kext takes a relative timeout of at most 10 s. A longer wait is a loop of slices. */
static int syncobj_wait_points(struct ac_drm_device *dev, uint32_t *handles, const uint64_t *points, unsigned n, int64_t deadline_ns, unsigned flags,
                               uint32_t *first_signaled)
{
   if (n == 0 || n > RN_UC_SYNC_MAX)
      return -EINVAL;
   struct rn_uc_syncobj_wait in;
   struct rn_uc_syncobj_wait_result out;
   struct hang_watch hw;
   memset(&hw, 0, sizeof(hw));
   for (;;) {
      int64_t now = (int64_t)now_ns();
      int64_t rel = deadline_ns > now ? deadline_ns - now : 0;
      if (rel > (int64_t)RN_HANG_SLICE_MS * 1000000)            /* short slices, so the hang check runs between them */
         rel = (int64_t)RN_HANG_SLICE_MS * 1000000;
      memset(&in, 0, sizeof(in));
      in.timeout_nsec = rel;
      in.count = n;
      in.flags = flags & (RN_UC_SYNCOBJ_WAIT_ALL | RN_UC_SYNCOBJ_WAIT_FOR_SUBMIT | RN_UC_SYNCOBJ_WAIT_AVAILABLE);
      for (unsigned i = 0; i < n; i++) {
         in.handles[i] = handles[i];
         in.points[i] = points ? points[i] : 0;
      }
      int r = call(dev, RN_UC_SYNCOBJ_WAIT, &in, sizeof(in), &out, sizeof(out));
      if (r == 0) {
         if (first_signaled)
            *first_signaled = out.first_signaled;
         return 0;
      }
      if (r != -ETIME)
         return r;
      if ((int64_t)now_ns() >= deadline_ns)
         return -ETIME;
      hang_check(dev, &hw);
   }
}

static int sp_create(struct util_sync_provider *p, uint32_t flags, uint32_t *handle)
{
   struct rn_uc_syncobj_create in = {flags & RN_UC_SYNCOBJ_CREATE_SIGNALED, 0};
   struct rn_uc_syncobj_create_result out;
   int r = call(PROVIDER_DEV(p), RN_UC_SYNCOBJ_CREATE, &in, sizeof(in), &out, sizeof(out));
   if (r == 0)
      *handle = out.handle;
   return r;
}

static int sp_destroy(struct util_sync_provider *p, uint32_t handle)
{
   struct rn_uc_syncobj_destroy in = {handle, 0};
   return call(PROVIDER_DEV(p), RN_UC_SYNCOBJ_DESTROY, &in, sizeof(in), NULL, 0);
}

static int sp_unsupported_fd(struct util_sync_provider *p, uint32_t handle, int *fd) { (void)p; (void)handle; (void)fd; return -ENOSYS; }
static int sp_unsupported_fd_to_handle(struct util_sync_provider *p, int fd, uint32_t *handle) { (void)p; (void)fd; (void)handle; return -ENOSYS; }
static int sp_unsupported_import(struct util_sync_provider *p, uint32_t handle, int fd) { (void)p; (void)handle; (void)fd; return -ENOSYS; }

static int sp_wait(struct util_sync_provider *p, uint32_t *handles, unsigned n, int64_t timeout_nsec, unsigned flags, uint32_t *first)
{
   return syncobj_wait_points(PROVIDER_DEV(p), handles, NULL, n, timeout_nsec, flags, first);
}

static int sp_timeline_wait(struct util_sync_provider *p, uint32_t *handles, uint64_t *points, unsigned n, int64_t timeout_nsec, unsigned flags,
                            uint32_t *first)
{
   return syncobj_wait_points(PROVIDER_DEV(p), handles, points, n, timeout_nsec, flags, first);
}

static int sp_array(struct ac_drm_device *dev, uint32_t selector, const uint32_t *handles, const uint64_t *points, uint32_t count)
{
   for (uint32_t done = 0; done < count; done += RN_UC_SYNC_MAX) {
      struct rn_uc_syncobj_array in;
      uint32_t n = count - done < RN_UC_SYNC_MAX ? count - done : RN_UC_SYNC_MAX;
      memset(&in, 0, sizeof(in));
      in.count = n;
      for (uint32_t i = 0; i < n; i++) {
         in.handles[i] = handles[done + i];
         in.points[i] = points ? points[done + i] : 0;
      }
      int r = call(dev, selector, &in, sizeof(in), NULL, 0);
      if (r)
         return r;
   }
   return 0;
}

static int sp_reset(struct util_sync_provider *p, const uint32_t *handles, uint32_t count) { return sp_array(PROVIDER_DEV(p), RN_UC_SYNCOBJ_RESET, handles, NULL, count); }
static int sp_signal(struct util_sync_provider *p, const uint32_t *handles, uint32_t count) { return sp_array(PROVIDER_DEV(p), RN_UC_SYNCOBJ_SIGNAL, handles, NULL, count); }
static int sp_timeline_signal(struct util_sync_provider *p, const uint32_t *handles, uint64_t *points, uint32_t count)
{
   return sp_array(PROVIDER_DEV(p), RN_UC_SYNCOBJ_SIGNAL, handles, points, count);
}

static int sp_query(struct util_sync_provider *p, uint32_t *handles, uint64_t *points, uint32_t count, uint32_t flags)
{
   (void)flags;                                               /* DRM_SYNCOBJ_QUERY_FLAGS_LAST_SUBMITTED: the kext answers the signaled value only */
   struct ac_drm_device *dev = PROVIDER_DEV(p);
   for (uint32_t done = 0; done < count; done += RN_UC_SYNC_MAX) {
      struct rn_uc_syncobj_array in, out;
      uint32_t n = count - done < RN_UC_SYNC_MAX ? count - done : RN_UC_SYNC_MAX;
      memset(&in, 0, sizeof(in));
      in.count = n;
      for (uint32_t i = 0; i < n; i++)
         in.handles[i] = handles[done + i];
      int r = call(dev, RN_UC_SYNCOBJ_QUERY, &in, sizeof(in), &out, sizeof(out));
      if (r)
         return r;
      for (uint32_t i = 0; i < n; i++)
         points[done + i] = out.points[i];
   }
   return 0;
}

static int sp_transfer(struct util_sync_provider *p, uint32_t dst, uint64_t dst_point, uint32_t src, uint64_t src_point, uint32_t flags)
{
   struct rn_uc_syncobj_transfer in = {src, dst, src_point, dst_point, flags, 0};
   return call(PROVIDER_DEV(p), RN_UC_SYNCOBJ_TRANSFER, &in, sizeof(in), NULL, 0);
}

static void dev_release(struct ac_drm_device *dev);

static void sp_finalize(struct util_sync_provider *p) { dev_release(PROVIDER_DEV(p)); }

/* vk_device owns a clone and finalizes it after the winsys is gone, so a clone is a reference to the same device */
static struct util_sync_provider *sp_clone(struct util_sync_provider *p)
{
   struct ac_drm_device *dev = PROVIDER_DEV(p);
   __atomic_add_fetch(&dev->refs, 1, __ATOMIC_RELAXED);
   return &dev->sync;
}

/* ---------------------------------------------------------------------------------------------------------------------------------------------- device */

static int info_query(struct ac_drm_device *dev, unsigned id, unsigned size, void *value, const struct drm_amdgpu_info *extra)
{
   struct drm_amdgpu_info req;
   if (extra)
      req = *extra;
   else
      memset(&req, 0, sizeof(req));
   req.return_pointer = 0;                                    /* the answer comes back in the output structure, not through a pointer */
   req.return_size = size;
   req.query = id;
   if (size == 0 || size > 4096)
      return -EINVAL;
   return call(dev, RN_UC_INFO_QUERY, &req, sizeof(req), value, size);
}

int ac_drm_device_initialize(int fd, bool is_virtio, uint32_t *major_version, uint32_t *minor_version, ac_drm_device **device_handle)
{
   (void)fd;
   (void)is_virtio;
   struct ac_drm_device *dev = calloc(1, sizeof(*dev));
   if (!dev)
      return -ENOMEM;
   /* First through the accelerator: it is an IOAccelerator, which the sandbox profile of system graphics lets a sandboxed process open; the probe's own client class is not. The
    * type is the one RedNaviAccel2 forwards to the probe (kRNComputeClientType in RedNaviAccel2/kern_accel2.cpp). A kext without it answers an error and the probe is opened directly. */
   kern_return_t kr = KERN_FAILURE;
   io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("RedNaviAccel2"));
   if (svc) {
      kr = IOServiceOpen(svc, mach_task_self(), 0x524e4301, &dev->conn);
      IOObjectRelease(svc);
   }
   if (kr != KERN_SUCCESS) {
      svc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("RedNaviProbe"));
      if (!svc) {
         free(dev);
         return -ENODEV;
      }
      kr = IOServiceOpen(svc, mach_task_self(), 0, &dev->conn);
      IOObjectRelease(svc);
   }
   if (kr != KERN_SUCCESS) {
      free(dev);
      return errno_of(kr);
   }
   pthread_mutex_init(&dev->lock, NULL);
   dev->trace = getenv("RN_BRIDGE_TRACE") != NULL;
   int r = call(dev, RN_UC_INFO, NULL, 0, &dev->info, sizeof(dev->info));
   if (r == 0 && (dev->info.version < 11 || dev->info.version > RN_UAPI_VERSION))
      r = -EPROTO;                                            /* the kext and the bridge were built for different interfaces */
   if (r == 0)
      dev->has_share = (dev->info.version >= 12);
   if (r == 0)
      r = info_query(dev, AMDGPU_INFO_DEV_INFO, sizeof(dev->dev_info), &dev->dev_info, NULL);
   if (r == 0) {
      dev->nbos = dev->info.bo_limit + 1;
      dev->bos = calloc(dev->nbos, sizeof(*dev->bos));
      if (!dev->bos)
         r = -ENOMEM;
   }
   if (r) {
      IOServiceClose(dev->conn);
      free(dev);
      return r;
   }
   /* The lower range from where DEV_INFO says it starts to its maximum; the 32-bit range is the 4 GB of the upper half whose high dword is address32_hi. */
   vamgr_init(&dev->low, dev->dev_info.virtual_address_offset, dev->dev_info.virtual_address_max);
   vamgr_init(&dev->high32, dev->dev_info.high_va_offset, dev->dev_info.high_va_offset + (1ull << 32));
   dev->next_ctx = 1;
   dev->refs = 1;
   display_info.width = dev->info.fb_width; display_info.height = dev->info.fb_height; display_info.pitch = dev->info.fb_pitch; display_info.surfaces = dev->info.fb_surfaces;
   __atomic_store_n(&last_dev, dev, __ATOMIC_RELEASE);
   dev->sync = (struct util_sync_provider) {
      .create = sp_create, .destroy = sp_destroy, .handle_to_fd = sp_unsupported_fd, .fd_to_handle = sp_unsupported_fd_to_handle,
      .import_sync_file = sp_unsupported_import, .export_sync_file = sp_unsupported_fd, .wait = sp_wait, .reset = sp_reset, .signal = sp_signal,
      .timeline_signal = sp_timeline_signal, .timeline_wait = sp_timeline_wait, .query = sp_query, .transfer = sp_transfer, .finalize = sp_finalize,
      .clone = sp_clone,
   };
   *major_version = 3;                                        /* what a DRM_AMDGPU_INFO user checks before it trusts the interface */
   *minor_version = 64;
   *device_handle = dev;
   return 0;
}

struct util_sync_provider *ac_drm_device_get_sync_provider(ac_drm_device *dev) { return &dev->sync; }
uintptr_t ac_drm_device_get_cookie(ac_drm_device *dev) { return (uintptr_t)dev; }
int ac_drm_device_get_fd(ac_drm_device *dev) { (void)dev; return -1; }

void ac_drm_device_deinitialize(ac_drm_device *dev)
{
   if (dev)
      dev_release(dev);
}

static void dev_release(struct ac_drm_device *dev)
{
   if (__atomic_sub_fetch(&dev->refs, 1, __ATOMIC_ACQ_REL) != 0)
      return;
   struct ac_drm_device *expected = dev;
   __atomic_compare_exchange_n(&last_dev, &expected, NULL, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED);
   IOServiceClose(dev->conn);                                 /* the kext frees the buffers, the address space and the syncobjs of a closed connection */
   free(dev->low.free_list);
   free(dev->high32.free_list);
   if (dev->bos) {
      for (uint32_t i = 0; i < dev->nbos; i++)
         free(dev->bos[i]);
      free(dev->bos);
   }
   pthread_mutex_destroy(&dev->lock);
   free(dev);
}

const char *ac_drm_get_marketing_name(ac_drm_device *device)
{
   switch (device->dev_info.device_id) {
   case 0x7480: return "AMD Radeon RX 7600";
   case 0x747e: return device->dev_info.pci_rev == 0xff ? "AMD Radeon RX 7700 XT" : "AMD Radeon RX 7800 XT";   /* one device ID, two boards */
   default: return "AMD Radeon Graphics";
   }
}

/* ---------------------------------------------------------------------------------------------------------------------------------------------- queries */

int ac_drm_query_info(ac_drm_device *dev, unsigned info_id, unsigned size, void *value)
{
   /* The kext takes one IB per submit and says so, but this layer sends the IBs of a RADV submission one after the other, so RADV may use its own default (124 for compute).
    * With the kext's 1, a submission that has a preamble and a command buffer never fits and RADV's submit loop does not end. */
   if (info_id == AMDGPU_INFO_MAX_IBS)
      return -EINVAL;
   return info_query(dev, info_id, size, value, NULL);
}

int ac_drm_read_mm_registers(ac_drm_device *dev, unsigned dword_offset, unsigned count, uint32_t instance, uint32_t flags, uint32_t *values)
{
   struct drm_amdgpu_info req;
   memset(&req, 0, sizeof(req));
   req.read_mmr_reg.dword_offset = dword_offset;
   req.read_mmr_reg.count = count;
   req.read_mmr_reg.instance = instance;
   req.read_mmr_reg.flags = flags;
   return info_query(dev, AMDGPU_INFO_READ_MMR_REG, count * sizeof(uint32_t), values, &req);
}

int ac_drm_query_hw_ip_count(ac_drm_device *dev, unsigned type, uint32_t *count)
{
   struct drm_amdgpu_info req;
   memset(&req, 0, sizeof(req));
   req.query_hw_ip.type = type;
   return info_query(dev, AMDGPU_INFO_HW_IP_COUNT, sizeof(*count), count, &req);
}

int ac_drm_query_hw_ip_info(ac_drm_device *dev, unsigned type, unsigned ip_instance, struct drm_amdgpu_info_hw_ip *info)
{
   struct drm_amdgpu_info req;
   memset(&req, 0, sizeof(req));
   req.query_hw_ip.type = type;
   req.query_hw_ip.ip_instance = ip_instance;
   int r = info_query(dev, AMDGPU_INFO_HW_IP_INFO, sizeof(*info), info, &req);
   if (r || type != AMDGPU_HW_IP_GFX || info->ip_discovery_version)
      return r;
   /* The kext has no graphics queue and answers all zero. Mesa takes the GFX level from the GFX IP version, so give it that of the compute engine (the same GC block) with no rings:
    * num_queues stays 0 and RADV offers compute queues only. */
   req.query_hw_ip.type = AMDGPU_HW_IP_COMPUTE;
   r = info_query(dev, AMDGPU_INFO_HW_IP_INFO, sizeof(*info), info, &req);
   info->available_rings = 0;
   return r;
}

int ac_drm_query_firmware_version(ac_drm_device *dev, unsigned fw_type, unsigned ip_instance, unsigned index, uint32_t *version, uint32_t *feature)
{
   struct drm_amdgpu_info req;
   struct drm_amdgpu_info_firmware fw;
   memset(&req, 0, sizeof(req));
   req.query_fw.fw_type = fw_type;
   req.query_fw.ip_instance = ip_instance;
   req.query_fw.index = index;
   int r = info_query(dev, AMDGPU_INFO_FW_VERSION, sizeof(fw), &fw, &req);
   if (r)
      return r;
   *version = fw.ver;
   *feature = fw.feature;
   return 0;
}

int ac_drm_query_uq_fw_area_info(ac_drm_device *dev, unsigned type, unsigned ip_instance, struct drm_amdgpu_info_uq_metadata *info)
{
   (void)dev; (void)type; (void)ip_instance; (void)info;
   return -EOPNOTSUPP;                                        /* user queues */
}

/* As libdrm's amdgpu_query_gpu_info and Mesa's ac_drm_query_gpu_info: DEV_INFO and, below GFX9 only, registers. The one register read left is GB_ADDR_CONFIG. */
int ac_drm_query_gpu_info(ac_drm_device *dev, struct amdgpu_gpu_info *info)
{
   const struct drm_amdgpu_info_device *d = &dev->dev_info;
   memset(info, 0, sizeof(*info));
   info->asic_id = d->device_id;
   info->chip_rev = d->chip_rev;
   info->chip_external_rev = d->external_rev;
   info->family_id = d->family;
   info->max_engine_clk = d->max_engine_clock;
   info->max_memory_clk = d->max_memory_clock;
   info->gpu_counter_freq = d->gpu_counter_freq;
   info->enabled_rb_pipes_mask = d->enabled_rb_pipes_mask;
   info->rb_pipes = d->num_rb_pipes;
   info->ids_flags = d->ids_flags;
   info->num_hw_gfx_contexts = d->num_hw_gfx_contexts;
   info->num_shader_engines = d->num_shader_engines;
   info->num_shader_arrays_per_engine = d->num_shader_arrays_per_engine;
   info->vram_type = d->vram_type;
   info->vram_bit_width = d->vram_bit_width;
   info->ce_ram_size = d->ce_ram_size;
   info->vce_harvest_config = d->vce_harvest_config;
   info->pci_rev_id = d->pci_rev;
   int r = ac_drm_read_mm_registers(dev, 0x263e, 1, 0xffffffff, 0, &info->gb_addr_cfg);
   if (r)
      return r;
   info->cu_active_number = d->cu_active_number;
   info->cu_ao_mask = d->cu_ao_mask;
   memcpy(&info->cu_bitmap[0][0], &d->cu_bitmap[0][0], sizeof(info->cu_bitmap));
   return 0;
}

int ac_drm_query_heap_info(ac_drm_device *dev, uint32_t heap, uint32_t flags, struct amdgpu_heap_info *info)
{
   struct drm_amdgpu_info_vram_gtt vg;
   int r = ac_drm_query_info(dev, AMDGPU_INFO_VRAM_GTT, sizeof(vg), &vg);
   if (r)
      return r;
   switch (heap) {
   case AMDGPU_GEM_DOMAIN_VRAM:
      info->heap_size = (flags & AMDGPU_GEM_CREATE_CPU_ACCESS_REQUIRED) ? vg.vram_cpu_accessible_size : vg.vram_size;
      info->max_allocation = vg.vram_cpu_accessible_size;
      return ac_drm_query_info(dev, (flags & AMDGPU_GEM_CREATE_CPU_ACCESS_REQUIRED) ? AMDGPU_INFO_VIS_VRAM_USAGE : AMDGPU_INFO_VRAM_USAGE,
                               sizeof(info->heap_usage), &info->heap_usage);
   case AMDGPU_GEM_DOMAIN_GTT:
      info->heap_size = vg.gtt_size;
      info->max_allocation = vg.vram_cpu_accessible_size;
      return ac_drm_query_info(dev, AMDGPU_INFO_GTT_USAGE, sizeof(info->heap_usage), &info->heap_usage);
   default:
      return -EINVAL;
   }
}

int ac_drm_query_sensor_info(ac_drm_device *dev, unsigned sensor_type, unsigned size, void *value)
{
   (void)dev; (void)sensor_type; (void)size; (void)value;
   return -EOPNOTSUPP;                                        /* the SMU is not asked for sensors yet */
}

int ac_drm_query_video_caps_info(ac_drm_device *dev, unsigned cap_type, unsigned size, void *value)
{
   struct drm_amdgpu_info req;                                /* the kext answers with the VCN 4.0 codec table (needs rednavi_vcn=3) */
   memset(&req, 0, sizeof(req));
   req.video_cap.type = cap_type;
   return info_query(dev, AMDGPU_INFO_VIDEO_CAPS, size, value, &req);
}

int ac_drm_query_gpuvm_fault_info(ac_drm_device *dev, unsigned size, void *value)
{
   return ac_drm_query_info(dev, AMDGPU_INFO_GPUVM_FAULT, size, value);
}

int ac_drm_vm_reserve_vmid(ac_drm_device *dev, uint32_t flags) { (void)dev; (void)flags; return 0; }
int ac_drm_vm_unreserve_vmid(ac_drm_device *dev, uint32_t flags) { (void)dev; (void)flags; return 0; }

int ac_drm_query_sw_info(ac_drm_device *dev, enum amdgpu_sw_info info, void *value)
{
   switch (info) {
   case amdgpu_sw_info_address32_hi:
      *(uint32_t *)value = (uint32_t)(dev->dev_info.high_va_offset >> 32);
      return 0;
   case amdgpu_sw_info_address_prt_wa_control_bit:
      *(uint32_t *)value = ~0u;                                /* "ignore", as the docs of this query say: no half of the address space is reserved for sparse residency here */
      return 0;
   default:
      return -EINVAL;
   }
}

/* ---------------------------------------------------------------------------------------------------------------------------------------------- buffers */

/* The Metal plug-in's hint (rn_vk_buffer_create_vram): the next allocations on this thread are buffers that should be in CPU-visible VRAM although they may also live in host
 * memory (VRAM|GTT, which otherwise goes to host memory, see below). They are small buffers that shader atomics work on; an atomic on host memory crosses PCIe. */
static __thread int t_prefer_vram;
__attribute__((visibility("default"))) void rn_bridge_prefer_vram(int on);
__attribute__((visibility("default"))) void rn_bridge_prefer_vram(int on) { t_prefer_vram = on; }

static int rn_bo_register(struct ac_drm_device *dev, const struct rn_uc_bo_info *info, struct amdgpu_bo **out_bo)
{
   if (!dev || !info || !out_bo || info->handle == 0)
      return -EINVAL;
   struct amdgpu_bo *b = calloc(1, sizeof(*b));
   if (!b) {
      struct rn_uc_bo_free f = {info->handle, 0};
      call(dev, RN_UC_BO_FREE, &f, sizeof(f), NULL, 0);
      return -ENOMEM;
   }
   b->handle = info->handle;
   b->size = info->size;
   b->placement = info->flags;
   b->refs = 1;

   pthread_mutex_lock(&dev->lock);
   if (b->handle >= dev->nbos) {
      uint32_t new_nbos = dev->nbos ? dev->nbos : 1025u;
      while (new_nbos <= b->handle) {
         if (new_nbos > (UINT32_MAX / 2u)) {
            pthread_mutex_unlock(&dev->lock);
            struct rn_uc_bo_free f = {b->handle, 0};
            call(dev, RN_UC_BO_FREE, &f, sizeof(f), NULL, 0);
            free(b);
            return -ENOMEM;
         }
         new_nbos *= 2u;
      }
      struct amdgpu_bo **grown = realloc(dev->bos, (size_t)new_nbos * sizeof(*grown));
      if (!grown) {
         pthread_mutex_unlock(&dev->lock);
         struct rn_uc_bo_free f = {b->handle, 0};
         call(dev, RN_UC_BO_FREE, &f, sizeof(f), NULL, 0);
         free(b);
         return -ENOMEM;
      }
      memset(grown + dev->nbos, 0, (size_t)(new_nbos - dev->nbos) * sizeof(*grown));
      dev->bos = grown;
      dev->nbos = new_nbos;
   }
   dev->bos[b->handle] = b;
   pthread_mutex_unlock(&dev->lock);
   *out_bo = b;
   return 0;
}

int ac_drm_bo_alloc(ac_drm_device *dev, struct amdgpu_bo_alloc_request *req, ac_drm_bo *bo)
{
   /* GDS, GWS and OA do not exist. VRAM requests come from the kext's VRAM allocator: a request that says NO_CPU_ACCESS gets the device-local pool the CPU cannot touch, any other the small
    * CPU-visible part of the aperture; a request for VRAM|GTT falls back to host memory when VRAM has no room.
    * RN_BRIDGE_NO_VRAM=1 serves everything from host memory, for comparison. */
   if (req->alloc_size == 0 || (req->preferred_heap & ~(uint32_t)(AMDGPU_GEM_DOMAIN_VRAM | AMDGPU_GEM_DOMAIN_GTT)))
      return -EINVAL;
   /* A VRAM|GTT buffer the CPU may map (command buffers, shader code, descriptors, uploads) goes to host memory: the CPU-visible VRAM is small and a write-combined mapping is slow
    * to read. The device-local pool is for NO_CPU_ACCESS buffers, the visible part for what asks for VRAM alone. */
   const int cpu_may_map = !(req->flags & AMDGPU_GEM_CREATE_NO_CPU_ACCESS) || (req->flags & AMDGPU_GEM_CREATE_CPU_ACCESS_REQUIRED);
   const int want_vram = (req->preferred_heap & AMDGPU_GEM_DOMAIN_VRAM) && !getenv("RN_BRIDGE_NO_VRAM") &&
                         !(cpu_may_map && (req->preferred_heap & AMDGPU_GEM_DOMAIN_GTT) && !t_prefer_vram && !getenv("RN_BRIDGE_VRAM_FIRST"));
   const int allow_gtt = (req->preferred_heap & AMDGPU_GEM_DOMAIN_GTT) || !(req->preferred_heap & AMDGPU_GEM_DOMAIN_VRAM) || !want_vram;
   struct rn_uc_bo_info out;
   int r = -ENOMEM;
   if (want_vram) {
      /* Linux may place a VRAM buffer anywhere and moves it to the visible part when the CPU maps it; this kext cannot move buffers, so only a buffer that says NO_CPU_ACCESS goes
       * to the device-local pool (the CPU never maps it); every other VRAM buffer gets the CPU-visible part of the aperture. */
      const uint32_t kind = (req->flags & AMDGPU_GEM_CREATE_NO_CPU_ACCESS) && !(req->flags & AMDGPU_GEM_CREATE_CPU_ACCESS_REQUIRED) ? RN_BO_VRAM : RN_BO_VRAM_VISIBLE;
      struct rn_uc_bo_create in = {req->alloc_size, kind, 0};
      r = call(dev, RN_UC_BO_CREATE, &in, sizeof(in), &out, sizeof(out));
   }
   if (r && allow_gtt) {
      struct rn_uc_bo_create in = {req->alloc_size, 0, 0};
      r = call(dev, RN_UC_BO_CREATE, &in, sizeof(in), &out, sizeof(out));
   }
   if (r)
      return r;
   struct amdgpu_bo *b = NULL;
   r = rn_bo_register(dev, &out, &b);
   if (r)
      return r;
   if (getenv("RN_BRIDGE_DEBUG"))
      fprintf(stderr, "rn-bridge: bo %u, %llu bytes, domain 0x%x flags 0x%llx -> placement %u\n", b->handle, (unsigned long long)out.size, req->preferred_heap, (unsigned long long)req->flags, b->placement);
   bo->abo = b;
   return 0;
}

int ac_drm_bo_free(ac_drm_device *dev, ac_drm_bo bo)
{
   struct amdgpu_bo *b = bo.abo;
   if (!dev || !b)
      return -EINVAL;
   uint32_t handle = 0;
   void *mapped = NULL;
   /* Clear dev->bos[handle] under dev->lock BEFORE sending RN_UC_BO_FREE to the kext:
    * the kext recycles freed handle slots immediately on the next RN_UC_BO_CREATE or
    * RN_UC_BO_IMPORT from another thread, so touching dev->bos[handle] after RN_UC_BO_FREE
    * would clobber a newly imported/created BO in that slot. */
   pthread_mutex_lock(&dev->lock);
   if (b->refs > 1) {
      b->refs--;
      pthread_mutex_unlock(&dev->lock);
      return 0;
   }
   b->refs = 0;
   handle = b->handle;
   mapped = b->cpu;
   b->cpu = NULL;
   b->cpu_len = 0;
   if (handle < dev->nbos && dev->bos[handle] == b)
      dev->bos[handle] = NULL;
   pthread_mutex_unlock(&dev->lock);

   if (mapped)
      IOConnectUnmapMemory64(dev->conn, handle, mach_task_self(), (mach_vm_address_t)(uintptr_t)mapped);
   struct rn_uc_bo_free f = {handle, 0};
   int r = call(dev, RN_UC_BO_FREE, &f, sizeof(f), NULL, 0);
   free(b);
   return r;
}

int ac_drm_bo_cpu_map(ac_drm_device *dev, ac_drm_bo bo, void **cpu)
{
   struct amdgpu_bo *b = bo.abo;
   if (!dev || !b || !cpu)
      return -EINVAL;
   if (b->placement == RN_BO_VRAM)
      return -EINVAL;                                          /* device-local VRAM: only the GPU reaches it */
   pthread_mutex_lock(&dev->lock);
   void *existing = b->cpu;
   pthread_mutex_unlock(&dev->lock);
   if (existing) {
      *cpu = existing;
      return 0;
   }
   mach_vm_address_t addr = 0;
   mach_vm_size_t len = 0;
   kern_return_t kr = IOConnectMapMemory64(dev->conn, b->handle, mach_task_self(), &addr, &len, kIOMapAnywhere);
   if (kr != KERN_SUCCESS)
      return errno_of(kr);
   void *mapped = (void *)(uintptr_t)addr;
   int dup_map = 0;
   pthread_mutex_lock(&dev->lock);
   if (!b->cpu) {
      b->cpu = mapped;
      b->cpu_len = len;
   } else {
      existing = b->cpu;
      dup_map = 1;
   }
   pthread_mutex_unlock(&dev->lock);
   if (dup_map) {
      IOConnectUnmapMemory64(dev->conn, b->handle, mach_task_self(), addr);
      *cpu = existing;
   } else {
      *cpu = mapped;
   }
   return 0;
}

int ac_drm_bo_cpu_unmap(ac_drm_device *dev, ac_drm_bo bo)
{
   struct amdgpu_bo *b = bo.abo;
   if (!dev || !b)
      return -EINVAL;
   pthread_mutex_lock(&dev->lock);
   void *mapped = b->cpu;
   b->cpu = NULL;
   b->cpu_len = 0;
   pthread_mutex_unlock(&dev->lock);
   if (!mapped)
      return 0;
   kern_return_t kr = IOConnectUnmapMemory64(dev->conn, b->handle, mach_task_self(), (mach_vm_address_t)(uintptr_t)mapped);
   const int r = errno_of(kr);
   if (r)
      errno = -r;
   return r;
}

#define RN_PIPE_TOK_SLOTS 64u

struct rn_pipe_token_entry {
   ino_t ino;
   off_t tag_len;
   uint64_t seq;
   struct rn_bo_token_blob blob;
};

static pthread_mutex_t g_pipe_tok_mu = PTHREAD_MUTEX_INITIALIZER;
static struct rn_pipe_token_entry g_pipe_toks[RN_PIPE_TOK_SLOTS];
static uint64_t g_pipe_tok_clock;
static int g_pipe_tok_hi_fd;

static void rn_pipe_tok_reclaim_closed_locked(int skip_fd)
{
   uint64_t live = 0;
   int listed = 0;
   int bytes = proc_pidinfo(getpid(), PROC_PIDLISTFDS, 0, NULL, 0);
   if (bytes > 0) {
      size_t alloc = (size_t)bytes + 64u * sizeof(struct proc_fdinfo);
      struct proc_fdinfo *fds = malloc(alloc);
      if (fds) {
         int got = proc_pidinfo(getpid(), PROC_PIDLISTFDS, 0, fds, (int)alloc);
         if (got > 0) {
            listed = 1;
            int nfds = got / (int)sizeof(struct proc_fdinfo);
            for (int k = 0; k < nfds; k++) {
               if (fds[k].proc_fd == skip_fd || fds[k].proc_fdtype != PROX_FDTYPE_PIPE)
                  continue;
               struct stat st;
               if (fstat(fds[k].proc_fd, &st) == 0 && st.st_ino != 0) {
                  for (unsigned i = 0; i < RN_PIPE_TOK_SLOTS; i++) {
                     if (g_pipe_toks[i].ino == st.st_ino && g_pipe_toks[i].tag_len == st.st_size) {
                        live |= ((uint64_t)1u << i);
                        break;
                     }
                  }
               }
            }
         }
         free(fds);
      }
   }
   if (!listed) {
      int limit = g_pipe_tok_hi_fd + 256;
      if (limit < 1024)
         limit = 1024;
      struct rlimit rl;
      if (getrlimit(RLIMIT_NOFILE, &rl) == 0 && rl.rlim_cur != RLIM_INFINITY && (rlim_t)limit > rl.rlim_cur)
         limit = (int)rl.rlim_cur;
      if (limit > 8192)
         limit = 8192;
      for (int fd = 0; fd < limit; fd++) {
         if (fd == skip_fd)
            continue;
         struct stat st;
         if (fstat(fd, &st) == 0 && S_ISFIFO(st.st_mode) && st.st_ino != 0) {
            for (unsigned i = 0; i < RN_PIPE_TOK_SLOTS; i++) {
               if (g_pipe_toks[i].ino == st.st_ino && g_pipe_toks[i].tag_len == st.st_size) {
                  live |= ((uint64_t)1u << i);
                  break;
               }
            }
         }
      }
   }
   for (unsigned i = 0; i < RN_PIPE_TOK_SLOTS; i++) {
      if ((live & ((uint64_t)1u << i)) == 0)
         memset(&g_pipe_toks[i], 0, sizeof(g_pipe_toks[i]));
   }
}

static int rn_token_fd_make(uint64_t hi, uint64_t lo, uint64_t size, uint32_t flags)
{
   struct rn_bo_token_blob blob;
   memset(&blob, 0, sizeof(blob));
   blob.magic = RN_BO_TOKEN_MAGIC;
   blob.version = 1;
   blob.token_hi = hi;
   blob.token_lo = lo;
   blob.size = size;
   blob.flags = flags;

   const char *force_pipe = getenv("RN_TOKEN_FORCE_PIPE");
   if (!force_pipe || force_pipe[0] != '1') {
      char cdir[1024];
      cdir[0] = 0;
#ifdef _CS_DARWIN_USER_TEMP_DIR
      if (confstr(_CS_DARWIN_USER_TEMP_DIR, cdir, sizeof(cdir)) == 0)
         cdir[0] = 0;
#endif
      const char *dirs[3] = { cdir, getenv("TMPDIR"), "/private/tmp" };
      for (int i = 0; i < 3; i++) {
         const char *d = dirs[i];
         if (!d || !d[0])
            continue;
         size_t dlen = strlen(d);
         while (dlen > 1 && d[dlen - 1] == '/')
            dlen--;
         char path[1024];
         int n = snprintf(path, sizeof(path), "%.*s/rnbt.XXXXXX", (int)dlen, d);
         if (n <= 0 || (size_t)n >= sizeof(path))
            continue;
         int fd = mkstemp(path);
         if (fd >= 0) {
            unlink(path);
            fcntl(fd, F_SETFD, FD_CLOEXEC);
            if (pwrite(fd, &blob, sizeof(blob), 0) == (ssize_t)sizeof(blob))
               return fd;
            close(fd);
         }
      }
   }

   /* Strict Seatbelt GPU sandbox fallback (Firefox/Chrome/WebKit GPU helpers):
    * pipe() requires zero filesystem permissions. XNU sets st_ino to the obfuscated
    * kernel pipe pointer (which XNU recycles from pipe_garbage after close) and
    * st_size to the unread buffered byte count; tagging pfd[1] with 41..167 bytes
    * distinguishes live token pipes from recycled raw pipes across dup()/close(). */
   int pfd[2] = {-1, -1};
   if (pipe(pfd) != 0)
      return -errno;
   fcntl(pfd[0], F_SETFD, FD_CLOEXEC);

   pthread_mutex_lock(&g_pipe_tok_mu);
   uint64_t seq = ++g_pipe_tok_clock;
   size_t tag_bytes = 41u + (size_t)(seq % 127u);
   uint8_t tag_buf[168];
   memset(tag_buf, 0, sizeof(tag_buf));
   memcpy(tag_buf, &blob, sizeof(blob));
   ssize_t tw = write(pfd[1], tag_buf, tag_bytes);
   int werr = errno;
   close(pfd[1]);
   if (tw != (ssize_t)tag_bytes) {
      pthread_mutex_unlock(&g_pipe_tok_mu);
      close(pfd[0]);
      return tw < 0 && werr ? -werr : -EIO;
   }
   struct stat st;
   if (fstat(pfd[0], &st) != 0 || st.st_ino == 0 || st.st_size != (off_t)tag_bytes) {
      int ferr = errno ? -errno : -EIO;
      pthread_mutex_unlock(&g_pipe_tok_mu);
      close(pfd[0]);
      return ferr;
   }

   int slot = -1;
   for (unsigned i = 0; i < RN_PIPE_TOK_SLOTS; i++) {
      if (g_pipe_toks[i].ino == st.st_ino) {
         if (slot < 0)
            slot = (int)i;
         else
            memset(&g_pipe_toks[i], 0, sizeof(g_pipe_toks[i]));
      }
   }
   if (slot < 0) {
      for (unsigned i = 0; i < RN_PIPE_TOK_SLOTS; i++) {
         if (g_pipe_toks[i].ino == 0) {
            slot = (int)i;
            break;
         }
      }
   }
   if (slot < 0) {
      rn_pipe_tok_reclaim_closed_locked(pfd[0]);
      for (unsigned i = 0; i < RN_PIPE_TOK_SLOTS; i++) {
         if (g_pipe_toks[i].ino == 0) {
            slot = (int)i;
            break;
         }
      }
   }
   if (slot < 0) {
      unsigned oldest = 0;
      for (unsigned i = 1; i < RN_PIPE_TOK_SLOTS; i++) {
         if (g_pipe_toks[i].seq < g_pipe_toks[oldest].seq)
            oldest = i;
      }
      slot = (int)oldest;
   }
   g_pipe_toks[slot].ino = st.st_ino;
   g_pipe_toks[slot].tag_len = st.st_size;
   g_pipe_toks[slot].seq = seq;
   g_pipe_toks[slot].blob = blob;
   if (pfd[0] > g_pipe_tok_hi_fd)
      g_pipe_tok_hi_fd = pfd[0];
   pthread_mutex_unlock(&g_pipe_tok_mu);
   return pfd[0];
}

static int rn_token_fd_read(int fd, struct rn_bo_token_blob *out)
{
   if (fd < 0 || !out)
      return -EINVAL;
   memset(out, 0, sizeof(*out));
   ssize_t r = pread(fd, out, sizeof(*out), 0);
   if (r < 0 && errno == ESPIPE) {
      struct stat st;
      if (fstat(fd, &st) == 0 && S_ISFIFO(st.st_mode) && st.st_ino != 0) {
         int found = 0;
         pthread_mutex_lock(&g_pipe_tok_mu);
         if (fd > g_pipe_tok_hi_fd)
            g_pipe_tok_hi_fd = fd;
         for (unsigned i = 0; i < RN_PIPE_TOK_SLOTS; i++) {
            if (g_pipe_toks[i].ino == st.st_ino && g_pipe_toks[i].tag_len == st.st_size) {
               *out = g_pipe_toks[i].blob;
               g_pipe_toks[i].seq = ++g_pipe_tok_clock;
               found = 1;
               break;
            }
         }
         pthread_mutex_unlock(&g_pipe_tok_mu);
         if (found)
            r = (ssize_t)sizeof(*out);
         else
            errno = ENOENT;
      }
   }
   if (r != (ssize_t)sizeof(*out))
      return r < 0 ? -errno : -EINVAL;
   if (out->magic != RN_BO_TOKEN_MAGIC || out->version != 1)
      return -EINVAL;
   return 0;
}

int ac_drm_bo_export(ac_drm_device *dev, ac_drm_bo bo, enum amdgpu_bo_handle_type type, uint32_t *shared_handle)
{
   if (!dev || !bo.abo || !shared_handle)
      return -EINVAL;
   const uint32_t handle = bo.abo->handle;
   if (type == amdgpu_bo_handle_type_kms) {
      *shared_handle = handle;
      return 0;
   }
   if (type == amdgpu_bo_handle_type_dma_buf_fd) {
      if (!dev->has_share)
         return -EOPNOTSUPP;
      struct rn_uc_bo_export in = {handle, 0};
      struct rn_uc_bo_export_result out;
      memset(&out, 0, sizeof(out));
      int r = call(dev, RN_UC_BO_EXPORT, &in, sizeof(in), &out, sizeof(out));
      if (r)
         return r;
      int fd = rn_token_fd_make(out.token_hi, out.token_lo, out.size, 0);
      if (fd < 0)
         return fd;
      *shared_handle = (uint32_t)fd;
      return 0;
   }
   return -EOPNOTSUPP;
}

int ac_drm_bo_import(ac_drm_device *dev, enum amdgpu_bo_handle_type type, uint32_t shared_handle, struct ac_drm_bo_import_result *output)
{
   if (!dev || !output)
      return -EINVAL;
   if (type == amdgpu_bo_handle_type_kms) {
      uint64_t size = 0;
      pthread_mutex_lock(&dev->lock);
      struct amdgpu_bo *b = (shared_handle > 0 && shared_handle < dev->nbos) ? dev->bos[shared_handle] : NULL;
      if (b) {
         b->refs++;
         size = b->size;
      }
      pthread_mutex_unlock(&dev->lock);
      if (!b)
         return -EOPNOTSUPP;
      output->bo.abo = b;
      output->alloc_size = size;
      return 0;
   }
   if (type == amdgpu_bo_handle_type_dma_buf_fd) {
      if (!dev->has_share)
         return -EOPNOTSUPP;
      struct rn_bo_token_blob blob;
      int r = rn_token_fd_read((int)shared_handle, &blob);
      if (r)
         return r;
      struct rn_uc_bo_import in = {blob.token_hi, blob.token_lo, 0, 0};
      struct rn_uc_bo_info out;
      memset(&out, 0, sizeof(out));
      r = call(dev, RN_UC_BO_IMPORT, &in, sizeof(in), &out, sizeof(out));
      if (r)
         return r;
      struct amdgpu_bo *b = NULL;
      r = rn_bo_register(dev, &out, &b);
      if (r)
         return r;
      output->bo.abo = b;
      output->alloc_size = b->size;
      return 0;
   }
   return -EOPNOTSUPP;
}

/* A buffer that is the display surface: VRAM at a fixed place, the same memory whichever connection holds it. */
static int scanout_bo_new(struct ac_drm_device *dev, uint32_t surface, struct amdgpu_bo **out)
{
   struct rn_uc_bo_create in = {0, RN_BO_SCANOUT, surface};
   struct rn_uc_bo_info info;
   int r = call(dev, RN_UC_BO_CREATE, &in, sizeof(in), &info, sizeof(info));
   if (r)
      return r;
   return rn_bo_register(dev, &info, out);
}


/* For a program that shows what it renders: maps display surface number `surface` (0 is the desktop's; 1 and 2 when the mode leaves room: XRGB8888, linear) and returns the pointer, its size
 * and the geometry. A Vulkan program imports the pointer with VK_EXT_external_memory_host and the GPU then writes the surface itself (ac_drm_create_bo_from_user_mem below); the
 * pointer is also good for the CPU (write-combined). rn_bridge_present makes the display scan out a surface. */
__attribute__((visibility("default")))
int rn_bridge_scanout(uint32_t surface, uint32_t *width, uint32_t *height, uint32_t *pitch_bytes, void **cpu, size_t *len);
__attribute__((visibility("default")))
static int query_head1_geometry(uint32_t *w, uint32_t *h, uint32_t *pitch)
{
   io_service_t svc = IOServiceGetMatchingService(0, IOServiceMatching("RedNaviDisplayHead"));
   if (!svc)
      return -ENODEV;
   uint32_t vals[3] = {0, 0, 0};
   CFStringRef keys[3] = {CFSTR("fb-width"), CFSTR("fb-height"), CFSTR("fb-pitch")};
   for (int i = 0; i < 3; i++) {
      CFTypeRef ref = IORegistryEntryCreateCFProperty(svc, keys[i], kCFAllocatorDefault, 0);
      if (ref) {
         if (CFGetTypeID(ref) == CFNumberGetTypeID())
            CFNumberGetValue((CFNumberRef)ref, kCFNumberSInt32Type, &vals[i]);
         CFRelease(ref);
      }
   }
   IOObjectRelease(svc);
   if (!vals[0] || !vals[1] || !vals[2])
      return -ENODEV;
   *w = vals[0];
   *h = vals[1];
   *pitch = vals[2];
   return 0;
}

int rn_bridge_scanout(uint32_t surface, uint32_t *width, uint32_t *height, uint32_t *pitch_bytes, void **cpu, size_t *len)
{
   struct ac_drm_device *dev = __atomic_load_n(&last_dev, __ATOMIC_ACQUIRE);
   if (!dev)
      return -ENODEV;
   if (surface >= 3 && surface <= 5) {
      uint32_t w = 0, h = 0, pitch = 0;
      void *scpu = NULL;
      size_t slen = 0;
      pthread_mutex_lock(&dev->lock);
      pitch = dev->scan1_pitch;
      w = dev->scan1_width;
      h = dev->scan1_height;
      scpu = dev->scan_cpu[surface];
      slen = dev->scan_len[surface];
      pthread_mutex_unlock(&dev->lock);
      if (!pitch) {
         if (query_head1_geometry(&w, &h, &pitch) != 0)
            return -ENODEV;
         pthread_mutex_lock(&dev->lock);
         if (!dev->scan1_pitch) {
            dev->scan1_width = w;
            dev->scan1_height = h;
            dev->scan1_pitch = pitch;
         } else {
            w = dev->scan1_width;
            h = dev->scan1_height;
            pitch = dev->scan1_pitch;
         }
         scpu = dev->scan_cpu[surface];
         slen = dev->scan_len[surface];
         pthread_mutex_unlock(&dev->lock);
      }
      if (!scpu) {
         struct amdgpu_bo *b = NULL;
         int r = scanout_bo_new(dev, surface, &b);
         if (r)
            return r;
         ac_drm_bo bo = {.abo = b};
         void *p = NULL;
         r = ac_drm_bo_cpu_map(dev, bo, &p);
         if (r) {
            ac_drm_bo_free(dev, bo);
            return r;
         }
         int dup_scan = 0;
         pthread_mutex_lock(&dev->lock);
         if (!dev->scan_cpu[surface]) {
            dev->scan_cpu[surface] = p;
            dev->scan_len[surface] = b->size;
            dev->scan_index[surface] = (int)surface;
            scpu = p;
            slen = b->size;
         } else {
            scpu = dev->scan_cpu[surface];
            slen = dev->scan_len[surface];
            dup_scan = 1;
         }
         pthread_mutex_unlock(&dev->lock);
         if (dup_scan)
            ac_drm_bo_free(dev, bo);
      }
      *width = w;
      *height = h;
      *pitch_bytes = pitch;
      *cpu = scpu;
      *len = slen;
      return 0;
   }
   uint32_t w = 0, h = 0, pitch = 0, nsurf = 0;
   void *scpu = NULL;
   size_t slen = 0;
   pthread_mutex_lock(&dev->lock);
   w = dev->info.fb_width;
   h = dev->info.fb_height;
   pitch = dev->info.fb_pitch;
   nsurf = dev->info.fb_surfaces;
   if (surface < 6) {
      scpu = dev->scan_cpu[surface];
      slen = dev->scan_len[surface];
   }
   pthread_mutex_unlock(&dev->lock);
   if (!pitch || surface >= nsurf || surface >= 6)
      return -ENODEV;
   if (!scpu) {
      struct amdgpu_bo *b = NULL;
      int r = scanout_bo_new(dev, surface, &b);
      if (r)
         return r;
      ac_drm_bo bo = {.abo = b};
      void *p = NULL;
      r = ac_drm_bo_cpu_map(dev, bo, &p);
      if (r) {
         ac_drm_bo_free(dev, bo);
         return r;
      }
      int dup_scan = 0;
      pthread_mutex_lock(&dev->lock);
      if (!dev->scan_cpu[surface]) {
         dev->scan_cpu[surface] = p;
         dev->scan_len[surface] = b->size;
         dev->scan_index[surface] = (int)surface;
         scpu = p;
         slen = b->size;
      } else {
         scpu = dev->scan_cpu[surface];
         slen = dev->scan_len[surface];
         dup_scan = 1;
      }
      w = dev->info.fb_width;
      h = dev->info.fb_height;
      pitch = dev->info.fb_pitch;
      pthread_mutex_unlock(&dev->lock);
      if (dup_scan)
         ac_drm_bo_free(dev, bo);
   }
   *width = w;
   *height = h;
   *pitch_bytes = pitch;
   *cpu = scpu;
   *len = slen;
   return 0;
}

/* The display's geometry and how many display surfaces exist (0 is the desktop's), without mapping any: what the swapchain's surface capabilities are made of. The kext is asked each
 * time, because the mode can change while the process runs; the surfaces mapped for another mode are then forgotten (their mappings stay), so that rn_bridge_scanout maps the new ones. */
__attribute__((visibility("default")))
int rn_bridge_scanout_info(uint32_t *width, uint32_t *height, uint32_t *pitch_bytes, uint32_t *surfaces);
__attribute__((visibility("default")))
int rn_bridge_scanout_info(uint32_t *width, uint32_t *height, uint32_t *pitch_bytes, uint32_t *surfaces)
{
   struct ac_drm_device *dev = __atomic_load_n(&last_dev, __ATOMIC_ACQUIRE);
   struct rn_uc_info now;
   if (dev && call(dev, RN_UC_INFO, NULL, 0, &now, sizeof(now)) == 0) {
      pthread_mutex_lock(&dev->lock);
      if (now.fb_width != dev->info.fb_width || now.fb_height != dev->info.fb_height || now.fb_pitch != dev->info.fb_pitch) {
         dev->info.fb_width = now.fb_width; dev->info.fb_height = now.fb_height; dev->info.fb_pitch = now.fb_pitch; dev->info.fb_surfaces = now.fb_surfaces;
         memset(dev->scan_cpu, 0, sizeof(dev->scan_cpu));
         display_info.width = now.fb_width; display_info.height = now.fb_height; display_info.pitch = now.fb_pitch; display_info.surfaces = now.fb_surfaces;
      }
      pthread_mutex_unlock(&dev->lock);
   }
   if (!display_info.pitch)
      return -ENODEV;
   *width = display_info.width;
   *height = display_info.height;
   *pitch_bytes = display_info.pitch;
   *surfaces = display_info.surfaces;
   return 0;
}

/* Page flip: the display scans out `surface` from the next vertical blank. With wait set, returns when it does (0), or 1 if that took more than 50 ms. */
__attribute__((visibility("default")))
int rn_bridge_present(uint32_t surface, int wait);
__attribute__((visibility("default")))
int rn_bridge_present(uint32_t surface, int wait)
{
   struct ac_drm_device *dev = __atomic_load_n(&last_dev, __ATOMIC_ACQUIRE);
   if (!dev)
      return -ENODEV;
   struct rn_uc_present in = {surface, wait ? RN_PRESENT_WAIT : 0};
   struct rn_uc_present_result out;
   int r = call(dev, RN_UC_PRESENT, &in, sizeof(in), &out, sizeof(out));
   return r ? r : (int)out.status;
}

__attribute__((visibility("default")))
int rn_bridge_bo_token_fd(uint64_t hi, uint64_t lo, uint64_t size);
__attribute__((visibility("default")))
int rn_bridge_bo_token_fd(uint64_t hi, uint64_t lo, uint64_t size)
{
   return rn_token_fd_make(hi, lo, size, 0);
}

__attribute__((visibility("default")))
int rn_bridge_bo_token_from_fd(int fd, uint64_t *hi, uint64_t *lo, uint64_t *size);
__attribute__((visibility("default")))
int rn_bridge_bo_token_from_fd(int fd, uint64_t *hi, uint64_t *lo, uint64_t *size)
{
   struct rn_bo_token_blob blob;
   int r = rn_token_fd_read(fd, &blob);
   if (r)
      return r;
   if (hi) *hi = blob.token_hi;
   if (lo) *lo = blob.token_lo;
   if (size) *size = blob.size;
   return 0;
}

__attribute__((visibility("default")))
int rn_bridge_share_publish(const struct rn_uc_share_publish *in, struct rn_uc_share_publish_result *out);
__attribute__((visibility("default")))
int rn_bridge_share_publish(const struct rn_uc_share_publish *in, struct rn_uc_share_publish_result *out)
{
   struct ac_drm_device *dev = __atomic_load_n(&last_dev, __ATOMIC_ACQUIRE);
   if (!dev || !in)
      return -ENODEV;
   if (!dev->has_share)
      return -EOPNOTSUPP;
   struct rn_uc_share_publish_result tmp;
   memset(&tmp, 0, sizeof(tmp));
   int r = call(dev, RN_UC_SHARE_PUBLISH, in, sizeof(*in), &tmp, sizeof(tmp));
   if (!r && out)
      *out = tmp;
   return r;
}

__attribute__((visibility("default")))
int rn_bridge_share_lookup(uint32_t sid, struct rn_uc_share_lookup_result *out);
__attribute__((visibility("default")))
int rn_bridge_share_lookup(uint32_t sid, struct rn_uc_share_lookup_result *out)
{
   struct ac_drm_device *dev = __atomic_load_n(&last_dev, __ATOMIC_ACQUIRE);
   if (!dev || !out)
      return -ENODEV;
   if (!dev->has_share)
      return -EOPNOTSUPP;
   struct rn_uc_share_lookup in = {sid, 0};
   memset(out, 0, sizeof(*out));
   return call(dev, RN_UC_SHARE_LOOKUP, &in, sizeof(in), out, sizeof(*out));
}

int ac_drm_create_bo_from_user_mem(ac_drm_device *dev, void *cpu, uint64_t size, ac_drm_bo *bo)
{
   if (!dev || !bo)
      return -EINVAL;
   /* The display surfaces the program got from rn_bridge_scanout are the kext's own memory and keep their special buffer; any other range goes through RN_UC_BO_USERPTR below. */
   int scan_surf = -1;
   pthread_mutex_lock(&dev->lock);
   for (uint32_t i = 0; i < 6; i++) {
      if (dev->scan_cpu[i] && cpu == dev->scan_cpu[i] && size != 0 && size <= dev->scan_len[i]) {
         scan_surf = (int)i;
         break;
      }
   }
   pthread_mutex_unlock(&dev->lock);
   if (scan_surf >= 0) {
      struct amdgpu_bo *b = NULL;
      int r = scanout_bo_new(dev, (uint32_t)scan_surf, &b);
      if (r)
         return r;
      bo->abo = b;
      return 0;
   }
   /* A page-aligned range of this process's own memory (an IOSurface's, for the Metal plug-in): the kext wires the pages and maps them for the GPU, nothing is copied. */
   if (((uintptr_t)cpu & 4095) || (size & 4095) || size == 0)
      return -EINVAL;
   struct rn_uc_bo_userptr in = {(uint64_t)(uintptr_t)cpu, size, 0, 0};
   struct rn_uc_bo_info out;
   int r = call(dev, RN_UC_BO_USERPTR, &in, sizeof(in), &out, sizeof(out));
   if (r)
      return r;
   struct amdgpu_bo *b = NULL;
   r = rn_bo_register(dev, &out, &b);                               /* 0: host memory; there is no kext mapping (b->cpu stays NULL: the caller has the memory) */
   if (r)
      return r;
   bo->abo = b;
   return 0;
}

int ac_drm_bo_set_metadata(ac_drm_device *dev, uint32_t bo_handle, struct amdgpu_bo_metadata *info)
{
   (void)dev; (void)bo_handle; (void)info;
   return 0;                                                  /* tiling and metadata stay in user space: nothing to share with another process yet */
}

int ac_drm_bo_query_info(ac_drm_device *dev, uint32_t bo_handle, struct amdgpu_bo_info *info)
{
   if (!dev || !info)
      return -EINVAL;
   uint64_t size = 0;
   uint32_t placement = 0;
   pthread_mutex_lock(&dev->lock);
   struct amdgpu_bo *b = (bo_handle > 0 && bo_handle < dev->nbos) ? dev->bos[bo_handle] : NULL;
   if (b) {
      size = b->size;
      placement = b->placement;
   }
   pthread_mutex_unlock(&dev->lock);
   if (!b)
      return -EINVAL;
   memset(info, 0, sizeof(*info));
   info->alloc_size = size;
   info->phys_alignment = 4096;
   if (placement == RN_BO_VRAM) {
      info->preferred_heap = AMDGPU_GEM_DOMAIN_VRAM;
      info->alloc_flags = AMDGPU_GEM_CREATE_NO_CPU_ACCESS;
   } else if (placement == RN_BO_VRAM_VISIBLE) {
      info->preferred_heap = AMDGPU_GEM_DOMAIN_VRAM;
      info->alloc_flags = AMDGPU_GEM_CREATE_CPU_ACCESS_REQUIRED;
   } else {
      info->preferred_heap = AMDGPU_GEM_DOMAIN_GTT;
   }
   return 0;
}

/* The queue is one and in order, so a buffer is idle when what was submitted last is done. The kext has no per-buffer record of its users. */
int ac_drm_bo_wait_for_idle(ac_drm_device *dev, ac_drm_bo bo, uint64_t timeout_ns, bool *busy)
{
   (void)bo;
   struct rn_uc_diag_req req = {0, 0};
   struct rn_uc_diag d;
   int r = call(dev, RN_UC_DIAG, &req, sizeof(req), &d, sizeof(d));
   if (r)
      return r;
   uint32_t expired = 1;
   if (d.seq_submitted != d.seq_signaled && (int32_t)(d.seq_signaled - d.seq_submitted) < 0)
      r = ac_drm_cs_query_fence_status(dev, 0, AMDGPU_HW_IP_COMPUTE, 0, 0, d.seq_submitted, timeout_ns, 0, &expired);
   *busy = !expired;
   return r;
}

/* ---------------------------------------------------------------------------------------------------------------------------------------------- address ranges and mappings */

int ac_drm_va_range_alloc(ac_drm_device *dev, enum amdgpu_gpu_va_range va_range_type, uint64_t size, uint64_t va_base_alignment, uint64_t va_base_required,
                          uint64_t *va_base_allocated, amdgpu_va_handle *va_range_handle, uint64_t flags)
{
   if (va_range_type != amdgpu_gpu_va_range_general || size == 0)
      return -EINVAL;
   /* The kext maps whole 4 KB pages: a range is rounded to them, and so is its alignment (RADV asks for 256 bytes for some small buffers; the next range would then start inside a page). */
   size = (size + 4095) & ~4095ull;
   if (va_base_alignment < 4096)
      va_base_alignment = 4096;
   /* Policy of the bridge, not of Linux: a buffer goes to the upper half only when it has to be reachable with a 32-bit pointer (AMDGPU_VA_RANGE_32_BIT). Everything else,
    * AMDGPU_VA_RANGE_HIGH included, is placed in the lower half, because a command buffer in the upper half hangs the compute queue and a buffer's use is not known here. */
   struct vamgr *m = (flags & AMDGPU_VA_RANGE_32_BIT) ? &dev->high32 : &dev->low;
   uint64_t va;
   pthread_mutex_lock(&dev->lock);
   int r = vamgr_alloc(m, size, va_base_alignment, va_base_required, &va);
   pthread_mutex_unlock(&dev->lock);
   if (r)
      return r;
   struct amdgpu_va *h = calloc(1, sizeof(*h));
   if (!h) {
      pthread_mutex_lock(&dev->lock);
      vamgr_free(m, va, size);
      pthread_mutex_unlock(&dev->lock);
      return -ENOMEM;
   }
   h->dev = dev;
   h->mgr = m;
   h->base = va;
   h->size = size;
   *va_base_allocated = va;
   *va_range_handle = h;
   return 0;
}

int ac_drm_va_range_free(amdgpu_va_handle h)
{
   if (!h)
      return 0;
   pthread_mutex_lock(&h->dev->lock);
   vamgr_free(h->mgr, h->base, h->size);
   pthread_mutex_unlock(&h->dev->lock);
   free(h);
   return 0;
}

int ac_drm_va_range_query(ac_drm_device *dev, enum amdgpu_gpu_va_range type, uint64_t *start, uint64_t *end)
{
   if (type != amdgpu_gpu_va_range_general)
      return -EINVAL;
   *start = dev->low.start;
   *end = dev->low.end;
   return 0;
}

/* DRM_AMDGPU_GEM_VA. The kext maps and unmaps exactly one range at a time: an unmap names the range of a map (RADV does that), and the page flags are always read, write and execute. */
static void track_map(struct ac_drm_device *dev, uint32_t handle, uint64_t va, uint64_t offset, uint64_t size)
{
   pthread_mutex_lock(&dev->lock);
   if (dev->nmaps < 4096)
   {
      dev->maps[dev->nmaps].handle = handle;
      dev->maps[dev->nmaps].va = va;
      dev->maps[dev->nmaps].offset = offset;
      dev->maps[dev->nmaps].size = size;
      dev->maps[dev->nmaps].when = now_ns();
      trace_take(dev, &dev->maps[dev->nmaps].by);
      dev->nmaps++;
   }
   pthread_mutex_unlock(&dev->lock);
}

static void track_unmap(struct ac_drm_device *dev, uint64_t va)
{
   pthread_mutex_lock(&dev->lock);
   for (uint32_t i = 0; i < dev->nmaps; i++) {
      if (dev->maps[i].va == va) {
         const uint32_t k = dev->nunmapped++ % 256;
         dev->unmapped[k].handle = dev->maps[i].handle;
         dev->unmapped[k].va = va;
         dev->unmapped[k].size = dev->maps[i].size;
         dev->unmapped[k].when = now_ns();
         dev->unmapped[k].mapped = dev->maps[i].when;
         dev->unmapped[k].map_by = dev->maps[i].by;
         trace_take(dev, &dev->unmapped[k].unmap_by);
         dev->maps[i] = dev->maps[--dev->nmaps];
         break;
      }
   }
   pthread_mutex_unlock(&dev->lock);
}

/* RN_BRIDGE_DUMP=dir: write every mapped range (up to 16 MB each) as dir/va_<hex>.bin at each submit, to replay a submission with tools/rn_test.c rawib */
static void dump_maps(struct ac_drm_device *dev, const char *dir)
{
   pthread_mutex_lock(&dev->lock);
   for (uint32_t i = 0; i < dev->nmaps; i++) {
      if (dev->maps[i].size > (16u << 20) || dev->maps[i].handle >= dev->nbos || !dev->bos[dev->maps[i].handle])
         continue;
      struct amdgpu_bo *b = dev->bos[dev->maps[i].handle];
      mach_vm_address_t addr = 0;
      mach_vm_size_t len = 0;
      int mapped_here = 0;
      void *cpu = b->cpu;
      if (!cpu) {
         if (IOConnectMapMemory64(dev->conn, b->handle, mach_task_self(), &addr, &len, kIOMapAnywhere) != KERN_SUCCESS)
            continue;
         cpu = (void *)(uintptr_t)addr;
         mapped_here = 1;
      }
      char path[512];
      snprintf(path, sizeof(path), "%s/va_%llx.bin", dir, (unsigned long long)dev->maps[i].va);
      FILE *f = fopen(path, "wb");
      if (f) {
         fwrite((char *)cpu + dev->maps[i].offset, 1, dev->maps[i].size, f);
         fclose(f);
      }
      if (mapped_here)
         IOConnectUnmapMemory64(dev->conn, b->handle, mach_task_self(), addr);
   }
   pthread_mutex_unlock(&dev->lock);
}

int ac_drm_bo_va_op_raw(ac_drm_device *dev, uint32_t bo_handle, uint64_t offset, uint64_t size, uint64_t addr, uint64_t flags, uint32_t ops)
{
   (void)flags;
   /* No buffer: a sparse (PRT) range. The kext has no page-fault-as-zero mapping, so the range is only reserved in the VA manager; touching it faults. Nothing to map or unmap. */
   if (bo_handle == 0 && (ops == AMDGPU_VA_OP_MAP || ops == AMDGPU_VA_OP_REPLACE || ops == AMDGPU_VA_OP_UNMAP || ops == AMDGPU_VA_OP_CLEAR))
      return 0;
   struct rn_uc_va_unmap un = {addr, size};
   struct rn_uc_va_map map = {bo_handle, 0, addr, offset, size};
   int r;
   switch (ops) {
   case AMDGPU_VA_OP_MAP:
      r = call(dev, RN_UC_VA_MAP, &map, sizeof(map), NULL, 0);
      if (!r) track_map(dev, bo_handle, addr, offset, size);
      else if (getenv("RN_BRIDGE_DEBUG"))
         fprintf(stderr, "rn-bridge: map failed: bo %u offset 0x%llx size 0x%llx at 0x%llx\n", bo_handle, (unsigned long long)offset, (unsigned long long)size, (unsigned long long)addr);
      return r;
   case AMDGPU_VA_OP_UNMAP:
   case AMDGPU_VA_OP_CLEAR:
      r = call(dev, RN_UC_VA_UNMAP, &un, sizeof(un), NULL, 0);
      if (!r) track_unmap(dev, addr);
      return r;
   case AMDGPU_VA_OP_REPLACE:
      call(dev, RN_UC_VA_UNMAP, &un, sizeof(un), NULL, 0);     /* nothing mapped there is not an error for a replace */
      track_unmap(dev, addr);
      r = call(dev, RN_UC_VA_MAP, &map, sizeof(map), NULL, 0);
      if (!r) track_map(dev, bo_handle, addr, offset, size);
      return r;
   default:
      return -EINVAL;
   }
}

int ac_drm_bo_va_op(ac_drm_device *dev, uint32_t bo_handle, uint64_t offset, uint64_t size, uint64_t addr, uint64_t flags, uint32_t ops)
{
   return ac_drm_bo_va_op_raw(dev, bo_handle, offset, size, addr, flags, ops);
}

/* The map is done when the call returns, so the timeline point is signaled right away; the syncobjs the update should wait for are already signaled by whoever made them. */
int ac_drm_bo_va_op_raw2(ac_drm_device *dev, uint32_t bo_handle, uint64_t offset, uint64_t size, uint64_t addr, uint64_t flags, uint32_t ops,
                         uint32_t vm_timeline_syncobj_out, uint64_t vm_timeline_point, uint64_t input_fence_syncobj_handles, uint32_t num_syncobj_handles)
{
   if (num_syncobj_handles) {
      const struct drm_amdgpu_cs_chunk_sem *in = (const struct drm_amdgpu_cs_chunk_sem *)(uintptr_t)input_fence_syncobj_handles;
      for (uint32_t i = 0; i < num_syncobj_handles; i++) {
         uint32_t h = in[i].handle;
         int r = syncobj_wait_points(dev, &h, NULL, 1, (int64_t)now_ns() + 10000000000ll, RN_UC_SYNCOBJ_WAIT_FOR_SUBMIT, NULL);
         if (r)
            return r;
      }
   }
   int r = ac_drm_bo_va_op_raw(dev, bo_handle, offset, size, addr, flags, ops);
   if (r == 0 && vm_timeline_syncobj_out) {
      struct rn_uc_syncobj_array a;
      memset(&a, 0, sizeof(a));
      a.count = 1;
      a.handles[0] = vm_timeline_syncobj_out;
      a.points[0] = vm_timeline_point;
      r = call(dev, RN_UC_SYNCOBJ_SIGNAL, &a, sizeof(a), NULL, 0);
   }
   return r;
}

/* ---------------------------------------------------------------------------------------------------------------------------------------------- contexts, submission, fences */

int ac_drm_cs_ctx_create2(ac_drm_device *dev, uint32_t priority, uint32_t *ctx_id)
{
   (void)priority;
   pthread_mutex_lock(&dev->lock);
   *ctx_id = dev->next_ctx++;                                  /* all contexts share the connection's queue and sequence numbers */
   pthread_mutex_unlock(&dev->lock);
   return 0;
}

int ac_drm_cs_ctx_free(ac_drm_device *dev, uint32_t ctx_id) { (void)dev; (void)ctx_id; return 0; }

int ac_drm_cs_ctx_stable_pstate(ac_drm_device *dev, uint32_t ctx_id, uint32_t op, uint32_t flags, uint32_t *out_flags)
{
   (void)dev; (void)ctx_id; (void)op; (void)flags;
   if (out_flags)
      *out_flags = 0;                                          /* AMDGPU_CTX_STABLE_PSTATE_NONE */
   return 0;
}

/* The kext reports work lost in a queue reset through the wait of a sequence number; a context-wide "was there a reset" flag is not kept yet. */
int ac_drm_cs_query_reset_state2(ac_drm_device *dev, uint32_t ctx_id, uint64_t *flags)
{
   (void)dev; (void)ctx_id;
   *flags = 0;
   return 0;
}

int ac_drm_cs_query_fence_status(ac_drm_device *dev, uint32_t ctx_id, uint32_t ip_type, uint32_t ip_instance, uint32_t ring, uint64_t fence_seq_no,
                                 uint64_t timeout_ns, uint64_t flags, uint32_t *expired)
{
   (void)ctx_id; (void)ip_instance; (void)ring;
   if ((ip_type != AMDGPU_HW_IP_COMPUTE && ip_type != AMDGPU_HW_IP_GFX && ip_type != AMDGPU_HW_IP_VCN_ENC && ip_type != AMDGPU_HW_IP_VCN_DEC) ||
       fence_seq_no == 0 || fence_seq_no > 0xffffffffull)   /* the queue is in the top bits of the number */
      return -EINVAL;
   uint64_t deadline;                                          /* libdrm: relative unless AMDGPU_QUERY_FENCE_TIMEOUT_IS_ABSOLUTE, AMDGPU_TIMEOUT_INFINITE for ever */
   if (timeout_ns == AMDGPU_TIMEOUT_INFINITE)
      deadline = UINT64_MAX;
   else if (flags & AMDGPU_QUERY_FENCE_TIMEOUT_IS_ABSOLUTE)
      deadline = timeout_ns;
   else
      deadline = now_ns() + timeout_ns;
   /* The kext resets a stuck queue only when one wait call sees no progress for its whole hang time (8 s), and the waits here are slices of at most 5 s: a hung
    * queue was never reset and every client of the card (WindowServer too) stayed blocked until a reboot. So the slices are watched here: when the queue's
    * fence has not moved for RN_HANG_RESET_MS within one wait, the queue is reset (the work in flight is reported lost, the queue runs again). */
   uint64_t last_progress = now_ns();
   uint32_t last_signaled = 0;
   int have_signaled = 0, reset_done = 0;
   for (;;) {
      uint64_t now = now_ns();
      uint64_t rel_ms = deadline > now ? (deadline - now) / 1000000 : 0;
      if (rel_ms > RN_WAIT_SLICE_MS)
         rel_ms = RN_WAIT_SLICE_MS;
      if (!reset_done && rel_ms > 1000)                       /* short slices near the hang time, so the check below runs in time */
         rel_ms = 1000;
      struct rn_uc_wait_seq in = {(uint32_t)fence_seq_no, (uint32_t)rel_ms};
      struct rn_uc_wait_seq_result out;
      int r = call(dev, RN_UC_WAIT_SEQ, &in, sizeof(in), &out, sizeof(out));
      if (r)
         return r;
      if (!out.reached && !reset_done) {
         if (!have_signaled || out.signaled != last_signaled) {
            last_signaled = out.signaled;                      /* progress (or the first look): the hang time starts again */
            have_signaled = 1;
            last_progress = now_ns();
         }
      }
      if (!out.reached && !reset_done && have_signaled && out.signaled == last_signaled && now_ns() - last_progress >= (uint64_t)RN_HANG_RESET_MS * 1000000 &&
          seq_ring((uint32_t)fence_seq_no) != 2) {             /* the kext has no reset for the VCN queue: the wait runs out instead */
         uint32_t which = seq_ring((uint32_t)fence_seq_no);    /* 1 graphics queue, 0 compute */
         struct rn_uc_reset_result rr;
         memset(&rr, 0, sizeof(rr));
         int rc = call(dev, RN_UC_QUEUE_RESET, &which, sizeof(which), &rr, sizeof(rr));
         fprintf(stderr, "rn bridge: %s queue made no progress for %u ms waiting for sequence 0x%x: reset -> %d, status %u, resets %u\n",
                 which ? "graphics" : "compute", RN_HANG_RESET_MS, (uint32_t)fence_seq_no, rc, rr.status, rr.resets);
         reset_done = 1;
         continue;
      }
      if (out.reached) {
         *expired = 1;                                         /* a sequence lost in a queue reset counts as expired, out.status says it was not run */
         return 0;
      }
      if (now_ns() >= deadline) {
         *expired = 0;
         return 0;
      }
   }
}

int ac_drm_cs_create_syncobj2(ac_drm_device *dev, uint32_t flags, uint32_t *handle) { return sp_create(&dev->sync, flags, handle); }
int ac_drm_cs_destroy_syncobj(ac_drm_device *dev, uint32_t handle) { return sp_destroy(&dev->sync, handle); }
int ac_drm_cs_syncobj_wait(ac_drm_device *dev, uint32_t *handles, unsigned n, int64_t timeout_nsec, unsigned flags, uint32_t *first)
{
   return syncobj_wait_points(dev, handles, NULL, n, timeout_nsec, flags, first);
}
int ac_drm_cs_syncobj_timeline_wait(ac_drm_device *dev, uint32_t *handles, uint64_t *points, unsigned n, int64_t timeout_nsec, unsigned flags, uint32_t *first)
{
   return syncobj_wait_points(dev, handles, points, n, timeout_nsec, flags, first);
}
int ac_drm_cs_syncobj_query2(ac_drm_device *dev, uint32_t *handles, uint64_t *points, unsigned n, uint32_t flags) { return sp_query(&dev->sync, handles, points, n, flags); }
int ac_drm_cs_syncobj_transfer(ac_drm_device *dev, uint32_t dst, uint64_t dst_point, uint32_t src, uint64_t src_point, uint32_t flags)
{
   return sp_transfer(&dev->sync, dst, dst_point, src, src_point, flags);
}
int ac_drm_cs_import_syncobj(ac_drm_device *dev, int shared_fd, uint32_t *handle) { (void)dev; (void)shared_fd; (void)handle; return -ENOSYS; }
int ac_drm_cs_syncobj_export_sync_file(ac_drm_device *dev, uint32_t syncobj, int *sync_file_fd) { (void)dev; (void)syncobj; (void)sync_file_fd; return -ENOSYS; }
int ac_drm_cs_syncobj_import_sync_file(ac_drm_device *dev, uint32_t syncobj, int sync_file_fd) { (void)dev; (void)syncobj; (void)sync_file_fd; return -ENOSYS; }
int ac_drm_cs_syncobj_export_sync_file2(ac_drm_device *dev, uint32_t syncobj, uint64_t point, uint32_t flags, int *sync_file_fd)
{
   (void)dev; (void)syncobj; (void)point; (void)flags; (void)sync_file_fd;
   return -ENOSYS;
}

void ac_drm_cs_chunk_fence_info_to_data(uint32_t bo_handle, uint64_t offset, struct drm_amdgpu_cs_chunk_data *data)
{
   data->fence_data.handle = bo_handle;
   data->fence_data.offset = offset * sizeof(uint64_t);
}

/* DRM_AMDGPU_CS: the chunks of one submit. The IB chunks are submitted one after the other (the kext takes one command buffer per submit): the waits go with the first, the
 * signals with the last, and the sequence number returned is the last one. The user-fence chunk is not needed (the fence is the kext's sequence number) and the buffer list is
 * not needed (everything mapped stays mapped). */
int ac_drm_cs_submit_raw2(ac_drm_device *dev, uint32_t ctx_id, uint32_t bo_list_handle, int num_chunks, struct drm_amdgpu_cs_chunk *chunks, uint64_t *seq_no)
{
   (void)ctx_id; (void)bo_list_handle;
   const struct drm_amdgpu_cs_chunk_ib *ibs[8];
   unsigned n_ibs = 0, n_in = 0, n_out = 0;
   /* The kext takes RN_UC_SUBMIT_SYNC_MAX of each per submit. FFmpeg's video decode signals one semaphore per reference picture (up to 16 for HEVC), so more are taken
    * here: the waits beyond the limit are waited for on the CPU before the submit, the signals beyond it follow the first signal (RN_UC_SYNCOBJ_TRANSFER attaches the
    * same sequence number). */
   enum { SYNC_MAX = 4 * RN_UC_SUBMIT_SYNC_MAX };
   rn_uc_sync_ref in[SYNC_MAX], out[SYNC_MAX];

   for (int i = 0; i < num_chunks; i++) {
      const struct drm_amdgpu_cs_chunk *c = &chunks[i];
      const void *data = (const void *)(uintptr_t)c->chunk_data;
      switch (c->chunk_id) {
      case AMDGPU_CHUNK_ID_IB:
         if (n_ibs == 8)
            return -EINVAL;
         ibs[n_ibs++] = data;
         break;
      case AMDGPU_CHUNK_ID_FENCE:
      case AMDGPU_CHUNK_ID_BO_HANDLES:
      case AMDGPU_CHUNK_ID_CP_GFX_SHADOW:
         break;
      case AMDGPU_CHUNK_ID_DEPENDENCIES:
      case AMDGPU_CHUNK_ID_SCHEDULED_DEPENDENCIES: {
         const struct drm_amdgpu_cs_chunk_dep *dep = data;
         for (uint32_t k = 0; k < c->length_dw * 4 / sizeof(*dep); k++) {
            uint32_t expired = 0;
            int r = ac_drm_cs_query_fence_status(dev, dep[k].ctx_id, dep[k].ip_type, dep[k].ip_instance, dep[k].ring, dep[k].handle, 10000000000ull, 0, &expired);
            if (r || !expired)
               return r ? r : -ETIME;
         }
         break;
      }
      case AMDGPU_CHUNK_ID_SYNCOBJ_IN:
      case AMDGPU_CHUNK_ID_SYNCOBJ_OUT: {
         const struct drm_amdgpu_cs_chunk_sem *sem = data;
         unsigned *n = c->chunk_id == AMDGPU_CHUNK_ID_SYNCOBJ_IN ? &n_in : &n_out;
         rn_uc_sync_ref *a = c->chunk_id == AMDGPU_CHUNK_ID_SYNCOBJ_IN ? in : out;
         for (uint32_t k = 0; k < c->length_dw * 4 / sizeof(*sem); k++) {
            if (*n == SYNC_MAX)
               return -EINVAL;
            a[(*n)++] = (rn_uc_sync_ref){sem[k].handle, 0, 0};
         }
         break;
      }
      case AMDGPU_CHUNK_ID_SYNCOBJ_TIMELINE_WAIT:
      case AMDGPU_CHUNK_ID_SYNCOBJ_TIMELINE_SIGNAL: {
         const struct drm_amdgpu_cs_chunk_syncobj *so = data;
         unsigned *n = c->chunk_id == AMDGPU_CHUNK_ID_SYNCOBJ_TIMELINE_WAIT ? &n_in : &n_out;
         rn_uc_sync_ref *a = c->chunk_id == AMDGPU_CHUNK_ID_SYNCOBJ_TIMELINE_WAIT ? in : out;
         for (uint32_t k = 0; k < c->length_dw * 4 / sizeof(*so); k++) {
            if (*n == SYNC_MAX)
               return -EINVAL;
            a[(*n)++] = (rn_uc_sync_ref){so[k].handle, 0, so[k].point};
         }
         break;
      }
      default:
         return -EINVAL;
      }
   }
   if (n_ibs == 0)
      return -EINVAL;

   uint32_t last_seq = 0;
   if (getenv("RN_BRIDGE_DUMP")) {
      dump_maps(dev, getenv("RN_BRIDGE_DUMP"));
      for (unsigned i = 0; i < n_ibs; i++)
         fprintf(stderr, "rn-bridge: dumped, ib %u at 0x%llx, %u bytes\n", i, (unsigned long long)ibs[i]->va_start, ibs[i]->ib_bytes);
   }
   /* The IBs of a graphics job go to the kext in one call and into the ring as one frame (rn_uc_submit_chain, after Darren's 957280b). A kext without it
    * refuses the larger struct, and the loop below sends them one by one. */
   unsigned n_gfx = 0;
   for (unsigned i = 0; i < n_ibs; i++)
      if (ibs[i]->ip_type == AMDGPU_HW_IP_GFX && ibs[i]->ib_bytes && !(ibs[i]->ib_bytes & 3))
         n_gfx++;
   if (n_ibs > 1 && n_gfx == n_ibs && n_in <= RN_UC_SUBMIT_SYNC_MAX && n_out <= RN_UC_SUBMIT_SYNC_MAX) {
      struct rn_uc_submit_chain job;
      memset(&job, 0, sizeof(job));
      job.first.ib_va = ibs[0]->va_start;
      job.first.ib_dwords = ibs[0]->ib_bytes / 4;
      job.first.flags = RN_SUBMIT_GFX;
      job.first.in_count = n_in;
      memcpy(job.first.in, in, n_in * sizeof(in[0]));
      job.first.out_count = n_out;
      memcpy(job.first.out, out, n_out * sizeof(out[0]));
      job.ib_count = n_ibs;
      for (unsigned i = 1; i < n_ibs; i++) {
         job.chain_va[i - 1] = ibs[i]->va_start;
         job.chain_dwords[i - 1] = ibs[i]->ib_bytes / 4;
      }
      struct rn_uc_submit_result res;
      if (getenv("RN_BRIDGE_DEBUG"))
         fprintf(stderr, "rn-bridge: submit a chain of %u IBs, %u waits, %u signals\n", n_ibs, n_in, n_out);
      int r = call(dev, RN_UC_SUBMIT, &job, sizeof(job), &res, sizeof(res));
      if (r != -EINVAL) {
         if (r)
            return r;
         __atomic_store_n(&dev->submitted_at[1][res.seq % 64], now_ns(), __ATOMIC_RELAXED);
         __atomic_store_n(&dev->last_seq[1], res.seq, __ATOMIC_RELAXED);
         *seq_no = res.seq;
         return 0;
      }
   }
   for (unsigned i = 0; i < n_ibs; i++) {
      const int vcn = ibs[i]->ip_type == AMDGPU_HW_IP_VCN_ENC || ibs[i]->ip_type == AMDGPU_HW_IP_VCN_DEC;   /* VCN 4.0: one unified queue */
      if ((ibs[i]->ip_type != AMDGPU_HW_IP_COMPUTE && ibs[i]->ip_type != AMDGPU_HW_IP_GFX && !vcn) || ibs[i]->ib_bytes == 0 || (ibs[i]->ib_bytes & 3))
         return -EINVAL;
      /* The kext holds at most RN_UC_SUBMIT_SYNC_MAX = 8 of each per submit; more than that is split nowhere, it is refused. */
      struct rn_uc_submit sub;
      memset(&sub, 0, sizeof(sub));
      sub.ib_va = ibs[i]->va_start;
      sub.ib_dwords = ibs[i]->ib_bytes / 4;
      sub.flags = vcn ? RN_SUBMIT_VCN : ibs[i]->ip_type == AMDGPU_HW_IP_GFX ? RN_SUBMIT_GFX : 0;
      if (i == 0) {
         for (unsigned k = RN_UC_SUBMIT_SYNC_MAX; k < n_in; k += RN_UC_SYNC_MAX) {   /* the waits the kext has no room for */
            uint32_t h[RN_UC_SYNC_MAX];
            uint64_t pt[RN_UC_SYNC_MAX];
            unsigned m = n_in - k < RN_UC_SYNC_MAX ? n_in - k : RN_UC_SYNC_MAX;
            for (unsigned j = 0; j < m; j++) {
               h[j] = in[k + j].handle;
               pt[j] = in[k + j].point;
            }
            int r = syncobj_wait_points(dev, h, pt, m, INT64_MAX, RN_UC_SYNCOBJ_WAIT_ALL | RN_UC_SYNCOBJ_WAIT_FOR_SUBMIT, NULL);
            if (r)
               return r;
         }
         sub.in_count = MIN2(n_in, RN_UC_SUBMIT_SYNC_MAX);
         memcpy(sub.in, in, sub.in_count * sizeof(in[0]));
      }
      if (i == n_ibs - 1) {
         sub.out_count = MIN2(n_out, RN_UC_SUBMIT_SYNC_MAX);
         memcpy(sub.out, out, sub.out_count * sizeof(out[0]));
      }
      struct rn_uc_submit_result res;
      if (getenv("RN_BRIDGE_DEBUG"))
         fprintf(stderr, "rn-bridge: submit ib_va 0x%llx, %u dwords, %u waits, %u signals (ib %u of %u)\n", (unsigned long long)sub.ib_va, sub.ib_dwords, sub.in_count, sub.out_count, i + 1, n_ibs);
      int r = call(dev, RN_UC_SUBMIT, &sub, sizeof(sub), &res, sizeof(res));
      if (r)
         return r;
      last_seq = res.seq;
      __atomic_store_n(&dev->submitted_at[seq_ring(res.seq)][res.seq % 64], now_ns(), __ATOMIC_RELAXED);
      __atomic_store_n(&dev->last_seq[seq_ring(res.seq)], res.seq, __ATOMIC_RELAXED);
      if (i == n_ibs - 1)
         for (unsigned k = RN_UC_SUBMIT_SYNC_MAX; k < n_out; k++) {         /* the signals the kext has no room for follow the first one */
            r = sp_transfer(&dev->sync, out[k].handle, out[k].point, out[0].handle, out[0].point, 0);
            if (r)
               return r;
         }
   }
   *seq_no = last_seq;
   return 0;
}

/* For the Metal plug-in: after it learns that work was lost to a queue reset, what the VM fault latch holds and what this process has (or had lately) mapped there. */
__attribute__((visibility("default"))) void rn_bridge_fault_report(void);
__attribute__((visibility("default"))) void rn_bridge_fault_report(void)
{
   struct ac_drm_device *dev = __atomic_load_n(&last_dev, __ATOMIC_ACQUIRE);
   if (dev)
      fault_report(dev);
}
