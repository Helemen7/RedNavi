// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors

// The compute path of the Metal plug-in on RADV (docs/M6_METAL_ON_RADV.md, step 1): a command queue, command buffers, a compute command encoder, buffers and compute pipeline
// states that run on rn_vk. These are classes of their own that declare the Metal protocols (not subclasses of the vendor classes of the Apple drivers, which are tied to the
// kernel's command path); Metal.framework only needs them to answer the protocols' methods. Only what the compute path uses is implemented; anything else sent to them is a
// bug to find (unrecognized selector), and the render and blit encoders are nil on purpose: WindowServer and Core Animation must stay on their software fallback.
//
// Gate: the device methods below hand out these objects only in a process that has RN_METAL_COMPUTE set in its environment. Without it newCommandQueue* answer nil, as before,
// and newBuffer* go to the superclass. A real command queue given to every process would make Core Animation ask for render pipelines at once.
//
// Private entry for the shader bypass (until the AIR to SPIR-V translator exists): -[RedNaviMTLDevice rn_newComputePipelineWithSPIRV:bufferCount:pushBytes:] returns an
// id<MTLComputePipelineState> built from raw SPIR-V (entry point "main"). Buffers are bound at indices 0..bufferCount-1 with -setBuffer:offset:atIndex: (offset must be 0),
// -setBytes:length:atIndex: with an index >= bufferCount fills the push constants.
#include <mach/mach_time.h>
#include <sys/sysctl.h>
#include <os/lock.h>
#include <dlfcn.h>
#import <Foundation/Foundation.h>
#import <CommonCrypto/CommonDigest.h>
#include <mach/mach_vm.h>
#pragma clang diagnostic ignored "-Wunguarded-availability-new"   // protocol methods newer than the deployment target are answered when Metal asks
#import <Metal/Metal.h>
#import <objc/runtime.h>
#import <objc/message.h>
#include <IOSurface/IOSurfaceRef.h>
#include <ImageIO/ImageIO.h>                    // RN_DUMP_PASSES
#include <sys/mman.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <stdatomic.h>
#include <unistd.h>
#include <pthread.h>
#include <stdlib.h>
#include "rn_vk.h"
#include "rn_vt_bridge.h"
#include "rn_air.h"
#include "metallib.h"

extern void rn_log(const char *fmt, ...);
extern int rn_diag;                      // diagnostics on (plugin.m): /Users/Shared/rednavi-log, or a test process

// Which processes get the plug-in's queues, textures and the rest: all of them by default. For tests, the file /Users/Shared/rednavi-on with names in it limits the plug-in to those
// processes, /Users/Shared/rednavi-deny keeps the named ones off, and /Users/Shared/rednavi-off (wins over everything) switches it off for all: with the card as the only display that is
// not a way back, WindowServer then crashes in a loop. RN_METAL_COMPUTE in the environment switches one process on. The files are looked at once per process.
static BOOL rn_gate(void) {
    static BOOL on;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        struct stat st;
        if (stat("/Users/Shared/rednavi-off", &st) == 0) { on = NO; return; }
        if (getenv("RN_METAL_COMPUTE") != NULL) { on = YES; return; }
        // /Users/Shared/rednavi-deny: processes kept off the device (one name per line), to find out whether a fault of one program comes from the device
        FILE *df = fopen("/Users/Shared/rednavi-deny", "r");
        if (df) {
            char dl[128]; extern const char *getprogname(void); BOOL denied = NO;
            while (fgets(dl, sizeof(dl), df)) { dl[strcspn(dl, "\r\n")] = 0; if (dl[0] && !strcmp(dl, getprogname())) denied = YES; }
            fclose(df);
            if (denied) { on = NO; return; }
        }
        // rednavi-on empty: every process; with lines in it: only the processes with these names (one per line), so a test can start with WindowServer alone
        FILE *f = fopen("/Users/Shared/rednavi-on", "r");
        // No file is the default: on. Who installed the plug-in wants it, and with the accelerator kext loaded WindowServer crashes in a loop when its only card has no Metal device.
        // A sandboxed process (Maps, the icon services) cannot read /Users/Shared (EPERM) and gets the same answer.
        if (!f) { on = YES; return; }
        char line[128], name[64]; extern const char *getprogname(void);
        strlcpy(name, getprogname(), sizeof(name));
        BOOL listed = NO, any = NO;
        while (fgets(line, sizeof(line), f)) { line[strcspn(line, "\r\n")] = 0; if (!line[0]) continue; any = YES; if (!strcmp(line, name)) listed = YES; }
        fclose(f);
        on = !any || listed;
    });
    return on;
}

static _Atomic long g_tex_live, g_tex_made; static _Atomic unsigned long g_tex_bytes;      // live textures and their bytes (the host copy and the image each take that much), for the log

// Diagnosis of leaks (2026-11-07: `leaks WindowServer` found thousands of buffers and textures nobody references): every buffer and texture notes where it was created (a short call stack,
// hashed), the log of the commit statistics lists the creation sites with the most objects still alive. Costs one backtrace per object; RN_SITES=0 in the environment turns it off.
#include <execinfo.h>
#define RN_NSITES 128
#define RN_MTL_SLOTS 31                 // binding slots per stage an encoder keeps (rn_slot_ok)
static struct rn_site { uint64_t h; long live; long made; char kind; char where[360]; } g_sites[RN_NSITES];
static os_unfair_lock g_sites_lock = OS_UNFAIR_LOCK_INIT;
static uint64_t rn_site_enter(char kind) {
    static int off = -1;
    if (off < 0) { const char *e = getenv("RN_SITES"); off = !rn_diag || (e && e[0] == '0'); }
    if (off) return 0;
    void *bt[12];
    int n = backtrace(bt, 12);
    uint64_t h = 1469598103934665603ull ^ (uint64_t)kind;
    for (int i = 1; i < n; i++) { h ^= (uint64_t)(uintptr_t)bt[i]; h *= 1099511628211ull; }
    os_unfair_lock_lock(&g_sites_lock);
    struct rn_site *e = NULL;
    for (int i = 0; i < RN_NSITES; i++) { if (g_sites[i].h == h) { e = &g_sites[i]; break; } if (!g_sites[i].h && !e) e = &g_sites[i]; }
    if (e && e->h != h) {                              // a new site: keep the names of the first frames (the plug-in's own are skipped to show the caller)
        e->h = h; e->kind = kind; e->where[0] = 0;
        char **sym = backtrace_symbols(bt, n);
        if (sym) { for (int i = 1; i < n && i < 8; i++) { char *sp = strstr(sym[i], "0x"); const char *nm = sp ? strchr(sp, ' ') : NULL; strlcat(e->where, nm ? nm + 1 : sym[i], sizeof(e->where)); strlcat(e->where, " < ", sizeof(e->where)); } free(sym); }
    }
    if (e) { e->live++; e->made++; }
    os_unfair_lock_unlock(&g_sites_lock);
    return h;
}
static void rn_site_leave(uint64_t h) {
    if (!h) return;
    os_unfair_lock_lock(&g_sites_lock);
    for (int i = 0; i < RN_NSITES; i++) if (g_sites[i].h == h) { g_sites[i].live--; break; }
    os_unfair_lock_unlock(&g_sites_lock);
}
static void rn_sites_report(void) {                    // the four sites with the most live objects
    os_unfair_lock_lock(&g_sites_lock);
    for (int k = 0; k < 4; k++) {
        int best = -1;
        for (int i = 0; i < RN_NSITES; i++) if (g_sites[i].h && g_sites[i].live > 0 && (best < 0 || g_sites[i].live > g_sites[best].live)) best = i;
        if (best < 0) break;
        rn_log("  alive %ld of %ld made [%c]: %s", g_sites[best].live, g_sites[best].made, g_sites[best].kind, g_sites[best].where);
        g_sites[best].live = -g_sites[best].live;       // mark as reported (restored below)
    }
    for (int i = 0; i < RN_NSITES; i++) if (g_sites[i].live < 0) g_sites[i].live = -g_sites[i].live;
    os_unfair_lock_unlock(&g_sites_lock);
}

static int rn_vk_format_of(MTLPixelFormat pf);
static rn_vk_image *rn_display_vram_peek(void *tex);
static int rn_park_drain(rn_vk *vk);
static void rn_srcdump(IOSurfaceRef surf, const uint8_t *src, size_t pitch, size_t w, size_t h);
static void rn_cmpdump(IOSurfaceRef surf, size_t w, size_t h, const uint8_t *gpu, unsigned seq);
static void rn_display_host_write_note(void *tex, const char *how);
static rn_vk *rn_vk_shared(void) {
    static rn_vk *vk;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        char err[200] = "";
        vk = rn_vk_open(NULL, err, sizeof(err));
        if (vk) {
            rn_vk_set_oom_drain(rn_park_drain);
            rn_log("RADV opened: %s", rn_vk_device_name(vk));
            // VCN video decode for VideoToolbox clients (RedNaviVideo, darrenintr's bridge). Opt-in while it is new: RN_VT_BRIDGE=1 or the file /Users/Shared/rednavi-video.
            if (getenv("RN_VT_BRIDGE") || access("/Users/Shared/rednavi-video", F_OK) == 0) {
                const uint32_t ops = rn_vk_video_codec_ops(vk);
                if (ops) rn_log("VideoToolbox bridge: %s (codec ops 0x%x)", rn_vt_bridge_install_lazy(ops, rn_vk_device_name(vk), rn_vk_shared) ? "armed" : "not armed", ops);
            }
            { char md[1024]; rn_vk_memory_describe(vk, md, sizeof(md)); rn_log("memory: %s", md); }
            if (getenv("RN_LATENCY_PROBE") || access("/Users/Shared/rednavi-latency", F_OK) == 0) { double mn, av, mx; rn_vk_latency_probe(vk, 200, &mn, &av, &mx); rn_log("empty submit and wait, 200 round trips: min %.0f us, average %.0f us, max %.0f us", mn, av, mx); 
            if (rn_diag) { double up, down; const int f = rn_vk_format_of(MTLPixelFormatBGRA8Unorm); rn_vk_bandwidth_probe(vk, f, 30, &up, &down); rn_log("1920x1080 BGRA copy, 30 each: host to card %.2f ms, card to host %.2f ms", up, down); } }
        }
        else rn_log("RADV not available: %s", err);
    });
    return vk;
}

// YES when this process is let in and RADV opens. A process that is not let in gets no device at all: with the native path a client sees an accelerator it cannot make a command queue on (WindowServer aborts and restarts forever).
BOOL rn_compute_usable(void) { return rn_gate() && rn_vk_shared() != NULL; }

#pragma clang diagnostic ignored "-Wprotocol"
#pragma clang diagnostic ignored "-Wincomplete-implementation"

@class RedNaviMTLComputePipelineState;
#define RN_TG_SLOTS 8
// The pipeline of `p` for the threadgroup lengths the app set (tgLen, by index): p itself when they are the ones it was built with, else a variant built once (rn_pso_build)
static void rn_probe_write_fcs(FILE *mf, id fn);     // RN_PROBE_DUMP: "fc <index or name> <hex bytes>" lines (defined after RedNaviMTLFunction)
@class RedNaviMTLBuffer;
static void rn_probe_write_buf(rn_vk *vk, RedNaviMTLBuffer *x, const char *fn);     // RN_PROBE_DUMP: a whole buffer to a file, staged through host memory when the CPU cannot map it
static NSMutableArray *rn_batch_keep(void);
static RedNaviMTLComputePipelineState *rn_pso_for_tg(RedNaviMTLComputePipelineState *p, const uint32_t *tgLen);

// The memory of a heap: one allocation of the heap's size, which the heap's buffers are ranges of (rn_vk_buffer_create_in). Each of them holds it, so it lives as long as the
// heap or any of its buffers.
@interface RNBacking : NSObject { @public rn_vk_buffer *b; BOOL host; }   // host: host memory counted in rn_buf_budget_take
@end
// The host buffer memory of one process. The kext wires at most 2 GB of host memory for the buffers of all processes (rednavi_bo_budget_mb), and WindowServer aborts when it
// cannot get a texture: an app that used it all up (Geekbench's Background Blur, with MetalPerformanceShaders retrying without end) took the desktop down with it. Every process
// but WindowServer stops at RN_BUFFER_BUDGET_MB (default 1280) of host buffers. Private buffers and the memory of Private heaps go to VRAM (rn_vk_buffer_create_device) and do
// not count here: raising this cap to fit Geekbench's 574 MB Private buffer in host memory instead (2026-11-24) left WindowServer short and the desktop glitched.
static _Atomic long g_proc_buf_bytes;
// WindowServer keeps the memory behaviour of before (Private buffers and heaps in host memory or visible VRAM, Shared as the storage mode, the old size answers) until the
// VRAM placement has been proven with apps: it is the process whose crash takes the desktop down.
static BOOL rn_is_ws(void) { static int v = -1; if (v < 0) v = !strcmp(getprogname(), "WindowServer"); return v; }
static __thread BOOL rn_force_host_;                 // newBufferWithBytesNoCopy: the buffer is made in host memory, which the caller's memory is copied into and out of
// Large Managed buffers go to VRAM (not in WindowServer); the file /Users/Shared/rednavi-managedhost keeps them in host memory as before.
static BOOL rn_managed_vram(void) { static int v = -1; if (v < 0) v = access("/Users/Shared/rednavi-managedhost", F_OK) != 0; return v; }
static BOOL rn_buf_budget_take(size_t bytes) {
    static long cap = -1;
    if (cap < 0) {
        const char *e = getenv("RN_BUFFER_BUDGET_MB");
        long mb = e ? atol(e) : 1280;
        cap = !strcmp(getprogname(), "WindowServer") || mb <= 0 ? LONG_MAX : mb << 20;
    }
    if (atomic_fetch_add(&g_proc_buf_bytes, (long)bytes) + (long)bytes > cap) { atomic_fetch_sub(&g_proc_buf_bytes, (long)bytes); return NO; }
    return YES;
}
static void rn_buf_budget_give(size_t bytes) { atomic_fetch_sub(&g_proc_buf_bytes, (long)bytes); }
// Where the CPU sees byte `off` of a buffer; NULL for a Private buffer in VRAM the CPU cannot map (the debugging dumps skip those).
static inline const uint8_t *rn_bufp(rn_vk_buffer *b, NSUInteger off) { const uint8_t *c = b ? (const uint8_t *)rn_vk_buffer_contents(b) : NULL; return c ? c + off : NULL; }
// Heap statistics for the 5-second report: heap memory alive (count, bytes), buffers made aliasable, buffers placed in a heap, buffers a heap could not place.
static _Atomic long g_hb_live, g_hb_bytes, g_hb_alias, g_hb_reuse, g_hb_new;
@implementation RNBacking
- (void)dealloc { if (b) { atomic_fetch_sub(&g_hb_live, 1); atomic_fetch_sub(&g_hb_bytes, (long)rn_vk_buffer_length(b)); if (host) rn_buf_budget_give(rn_vk_buffer_length(b)); rn_vk_buffer_destroy(rn_vk_shared(), b); } }
@end
@interface NSObject (RNHeapAlias)
- (void)rn_aliased:(id)buffer;
- (void)rn_unplace:(const void *)buffer at:(NSUInteger)offset;
@end

@interface RedNaviMTLBuffer : NSObject {
@public
    rn_vk_buffer *b;
    RNBacking *backing;                              // a heap's buffer: the heap's memory, which b is a range of
    id heap_;                                        // the RedNaviMTLHeap it was made from
    BOOL aliasable_;
    BOOL placed_;                                    // its range is in the heap's list of taken ranges
    id<MTLDevice> dev;
    NSUInteger len;
    NSUInteger options;
    NSString *label_;
    void *userPtr;                                   // newBufferWithBytesNoCopy: the caller's memory, copied in before and out after each command buffer
    void *seen_;                                     // what the last copy in read from it: only bytes the card changed since are copied out
    uint64_t site_;
    void (^userDealloc)(void *, NSUInteger);
    BOOL hostBudget_;                                // its memory is host memory counted in rn_buf_budget_take
    NSUInteger heapOffset_;                          // a heap's buffer: its offset in the heap's memory
    BOOL managedDev_;                                // a Managed buffer in VRAM the CPU cannot map (the host budget refused it): the CPU works on shadow_
    void *shadow_;                                   // managedDev_: the CPU's copy, made on the first contents; the card's bytes come into it only on synchronizeResource (rn_synchronized)
    rn_vk_buffer *shbuf_;                            // shadow_ is the mapping of this host buffer (counted in rn_buf_budget_take): the card copies to and from it directly; else shadow_ is anonymous memory
    // managedDev_: whether the card may have written the buffer since its last readback (a command buffer named it, or its address went into an argument buffer), and whether it was read back once
    _Atomic BOOL cardTouched_; BOOL addrTaken_, syncedOnce_;
    uint64_t shHash_; BOOL shHashed_, declared_, msdSaid_;            // RN_MSD_CHECK: hash of the CPU's copy when it last matched the card's, and whether didModifyRange came since
    NSRange *dirty_; unsigned ndirty_, cdirty_;      // managedDev_: the ranges didModifyRange announced and the card has not got yet (under g_dirty_mu; a buffer with some is in g_dirty)
}
+ (void)rn_flushDirty:(RedNaviMTLBuffer *)one;
- (instancetype)initWithDevice:(id<MTLDevice>)d length:(NSUInteger)l options:(NSUInteger)o;
- (instancetype)initWithDevice:(id<MTLDevice>)d backing:(RNBacking *)k buffer:(rn_vk_buffer *)sub length:(NSUInteger)l options:(NSUInteger)o heap:(id)h;
@end

static uint64_t rn_fnv64(const void *p, size_t n) { const uint64_t *w = p; uint64_t h = 1469598103934665603ull; for (size_t i = 0; i < n / 8; i++) h = (h ^ w[i]) * 1099511628211ull; const uint8_t *c = (const uint8_t *)p + (n & ~(size_t)7); for (size_t i = 0; i < (n & 7); i++) h = (h ^ c[i]) * 1099511628211ull; return h; }
static int rn_msd_check(void) { static int v = -1; if (v < 0) v = getenv("RN_MSD_CHECK") != NULL; return v; }
static _Atomic long g_shTotal;                       // bytes of shadow copies in host buffers (RN_SHBUF)
@implementation RedNaviMTLBuffer
- (uint64_t)gpuAddress { addrTaken_ = YES; return b ? rn_vk_buffer_address(rn_vk_shared(), b) : 0; }       // the buffer's address on the card (0 without buffer device addresses): an argument buffer holds it
- (MTLResourceID)gpuResourceID { MTLResourceID r = {0}; return r; }
- (kern_return_t)setOwnerWithIdentity:(task_id_token_t)token { return 0; }
+ (void)load { class_addProtocol(self, @protocol(MTLBuffer)); class_addProtocol(self, @protocol(MTLResource)); }
- (instancetype)initWithDevice:(id<MTLDevice>)d length:(NSUInteger)l options:(NSUInteger)o {
    if ((self = [super init])) {
        rn_vk *vk = rn_vk_shared();
        const size_t want = l ? l : 1;
        const NSUInteger sm = o & MTLResourceStorageModeMask;
        BOOL host = NO;                              // in host memory, counted in the per-process budget
        if (vk) {
            // A small Private or Managed buffer (counters, histograms, accumulators: what shader atomics work on) goes to CPU-visible VRAM, where atomics stay on the card
            // (rn_vk_buffer_create_vram); the CPU still reaches it through the BAR. Geekbench's Hough accumulator is a Managed buffer of 1.1 MB.
            // With RN_MANAGED_SMALL_DEV the ones up to RN_MSD_MIN bytes (default 64 KB) stay here too: counters that a kernel bumps and the CPU reads without synchronizeResource
            // (Geekbench Feature Matching reads 34 buffers of 4 bytes that way, which is enough on unified memory) must be coherent, and a device copy left the CPU's stale (failed validation).
            static long msdMin = -1; if (msdMin < 0) { const char *e = getenv("RN_MSD_MIN"); msdMin = e ? atol(e) : 65536; }
            static int msdOn = -1; if (msdOn < 0) { const char *e = getenv("RN_MANAGED_SMALL_DEV"); msdOn = e ? e[0] == '1' : !rn_is_ws(); }   // on outside WindowServer; RN_MANAGED_SMALL_DEV=0 turns it off
            const BOOL msd = msdOn && (long)want > msdMin;
            if ((sm == MTLResourceStorageModePrivate || (sm == MTLResourceStorageModeManaged && !rn_is_ws() && !getenv("RN_MANAGED_SMALL_HOST") && !msd)) && want <= (2u << 20)) b = rn_vk_buffer_create_vram(vk, want);
            // RN_MANAGED_SMALL_DEV: a small Managed buffer like a large one, in device VRAM with a CPU copy in cached memory (the CPU read the BAR copy at about 44 MB/s; Geekbench
            // Photo Filter and RAW copy out of these between command buffers). Atomics stay in VRAM, unlike RN_MANAGED_SMALL_HOST, which put them in host memory (GPU hangs, 2026-12-14).
            else if (sm == MTLResourceStorageModeManaged && want <= (2u << 20) && msd && !rn_force_host_ && !rn_is_ws() && (b = rn_vk_buffer_create_device(vk, want))) managedDev_ = YES;
            // A Shared buffer up to 16 MB goes there too (not in WindowServer): kernels read it at VRAM latency instead of over PCIe. MPS keeps convolution weights in Shared
            // buffers, and a convolution's few waves wait on each of their loads (Geekbench's ML workloads). The CPU writes it through the BAR and reads it uncached.
            else if (sm == MTLResourceStorageModeShared && want <= (16u << 20) && !rn_force_host_ && !rn_is_ws() && !getenv("RN_SHARED_HOST")) b = rn_vk_buffer_create_vram(vk, want);
            // A larger Private buffer goes to VRAM the CPU cannot map (contents is NULL, as Metal defines it for Private). Shared and Managed buffers stay in host memory.
            if (!b && sm == MTLResourceStorageModePrivate && !rn_force_host_ && !rn_is_ws()) {
                b = rn_vk_buffer_create_device(vk, want);
                if (!b) { static _Atomic unsigned said; if (atomic_fetch_add(&said, 1) < 20) rn_log("Private buffer of %lu bytes: VRAM refused it, host memory", (unsigned long)l); }
            }
            // A larger Managed buffer too, as Managed memory is on a discrete card: kernels read and write it at the card's rate, not over PCIe (measured 2026-11-26: copies 464 GB/s
            // in VRAM against 27 GB/s with one side in host memory; every slow Geekbench kernel had only Managed buffers in host memory). The CPU gets its own copy (contents),
            // sent to the card by didModifyRange and read back after synchronizeResource.
            // The small ones the visible-VRAM budget refused stay in host memory: every didModifyRange on a device buffer waits for the card.
            if (!b && sm == MTLResourceStorageModeManaged && want > (2u << 20) && !rn_force_host_ && !rn_is_ws() && rn_managed_vram() && (b = rn_vk_buffer_create_device(vk, want))) {
                managedDev_ = YES;
                static _Atomic unsigned long made, mb; const unsigned long k = atomic_fetch_add(&made, 1) + 1, m = atomic_fetch_add(&mb, want >> 20) + (want >> 20);
                if (k <= 5 || k % 200 == 0) rn_log("Managed buffers in VRAM: %lu made so far, %lu MB", k, m);
            }
            if (!b && rn_buf_budget_take(want)) {
                b = rn_vk_buffer_create(vk, want);
                if (b) host = YES; else rn_buf_budget_give(want);
            }
            // A Managed buffer the host budget refused goes to VRAM the same way.
            if (!b && sm == MTLResourceStorageModeManaged && !rn_force_host_ && !rn_is_ws() && (b = rn_vk_buffer_create_device(vk, want))) {
                managedDev_ = YES;
                static _Atomic unsigned said; if (atomic_fetch_add(&said, 1) < 20) rn_log("Managed buffer of %lu bytes: over the host budget, in VRAM with a CPU copy", (unsigned long)l);
            }
        }
        if (!b) {                                    // rate-limited: MetalPerformanceShaders retries a failed allocation without end
            static _Atomic unsigned long fails;
            const unsigned long n = atomic_fetch_add(&fails, 1) + 1;
            if (n <= 20 || n % 100000 == 0) rn_log("buffer of %lu bytes, storage %lu: allocation failed, nil (%lu so far; host buffers of this process %ld MB)", (unsigned long)l, (unsigned long)(sm >> MTLResourceStorageModeShift), n, atomic_load(&g_proc_buf_bytes) >> 20);
            return nil;
        }
        hostBudget_ = host;
        dev = d; len = l; options = o; site_ = rn_site_enter('B');
        if (rn_vk_buffer_contents(b)) memset(rn_vk_buffer_contents(b), 0, l ? l : 1);    // a device-local buffer was zeroed on the card
        if ((rn_diag && getenv("RN_LOG_BUFFERS"))) rn_log("new buffer %p: %lu bytes, options 0x%lx, contents %p", self, (unsigned long)l, (unsigned long)o, rn_vk_buffer_contents(b));
    }
    return self;
}
// A heap's buffer, sub a range of the heap's memory k. Its memory is not cleared (a heap's resources start with whatever the memory holds, an aliased one with what the one
// before left).
- (instancetype)initWithDevice:(id<MTLDevice>)d backing:(RNBacking *)k buffer:(rn_vk_buffer *)sub length:(NSUInteger)l options:(NSUInteger)o heap:(id)h {
    if ((self = [super init])) {
        backing = k; heap_ = h; b = sub;
        dev = d; len = l; options = o; site_ = rn_site_enter('B');
    }
    return self;
}
- (void)dealloc {
    rn_site_leave(site_);
    if (placed_) [heap_ rn_unplace:(__bridge void *)self at:heapOffset_];
    if (userPtr) { @synchronized([RedNaviMTLBuffer class]) { [[RedNaviMTLBuffer noCopyBuffers] removeObject:self]; } if (userDealloc) userDealloc(userPtr, len); }
    if (shbuf_) { rn_buf_budget_give(len ? len : 1); atomic_fetch_sub(&g_shTotal, (long)(len ? len : 1)); rn_vk_buffer_destroy(rn_vk_shared(), shbuf_); }
    else if (shadow_) munmap(shadow_, len ? len : 1);
    free(dirty_);
    free(seen_);
    if (b) { if (!backing && hostBudget_) rn_buf_budget_give(len ? len : 1); rn_vk_buffer_destroy(rn_vk_shared(), b); }   // a heap's buffer: only its range (the heap's memory is the backing's)
}
+ (NSHashTable *)noCopyBuffers { static NSHashTable *t; static dispatch_once_t o; dispatch_once(&o, ^{ t = [NSHashTable weakObjectsHashTable]; }); return t; }
// The buffers made over the caller's memory: what the caller wrote goes into the RADV buffer before a command buffer runs, what the GPU wrote comes back after it.
// Copies to and from memory the caller owns. The caller can unmap or truncate it while the command buffer is being committed (it was the crash of 2026-11-07: SIGSEGV and SIGBUS in
// memmove under -commitBody), so the copy goes through the kernel, which answers an error where memmove would fault.
// Do two byte ranges differ? libsystem's memcmp took 1600 of the 8700 ms of a WindowServer animation sample (the surface sync compares every row with the host copy at every use); this one reads
// 64 bytes a step with SSE2 and stops at the first difference. Same answer as memcmp(a, b, n) != 0.
#if defined(__SSE2__)
#include <emmintrin.h>
static inline BOOL rn_differs(const void *pa, const void *pb, size_t n) {
    const uint8_t *a = pa, *b = pb;
    while (n >= 64) {
        __m128i e0 = _mm_cmpeq_epi8(_mm_loadu_si128((const __m128i *)a), _mm_loadu_si128((const __m128i *)b));
        __m128i e1 = _mm_cmpeq_epi8(_mm_loadu_si128((const __m128i *)(a + 16)), _mm_loadu_si128((const __m128i *)(b + 16)));
        __m128i e2 = _mm_cmpeq_epi8(_mm_loadu_si128((const __m128i *)(a + 32)), _mm_loadu_si128((const __m128i *)(b + 32)));
        __m128i e3 = _mm_cmpeq_epi8(_mm_loadu_si128((const __m128i *)(a + 48)), _mm_loadu_si128((const __m128i *)(b + 48)));
        if (_mm_movemask_epi8(_mm_and_si128(_mm_and_si128(e0, e1), _mm_and_si128(e2, e3))) != 0xffff) return YES;
        a += 64; b += 64; n -= 64;
    }
    return n ? memcmp(a, b, n) != 0 : NO;
}
#else
static inline BOOL rn_differs(const void *a, const void *b, size_t n) { return memcmp(a, b, n) != 0; }
#endif
// In WindowServer the memory is its own (CoreAnimation's backing stores), and the kernel copy cost a mach message and an extra pass over the data on every commit (45% of the commit body in a
// 12 s sample of an animation, 2026-12-06). There the range is checked with one region query and copied directly. The switch /Users/Shared/rednavi-safecopy goes back to the kernel copy.
static BOOL rn_direct_copy_ok(const void *src, size_t n) {
    static int on = -1;
    if (on < 0) on = rn_is_ws() && access("/Users/Shared/rednavi-safecopy", F_OK) != 0;
    if (!on || n < 4096) return NO;
    // The range is looked up every time. A range trusted for 200 ms after one lookup (mach_vm_region cost 1800 of 8500 ms of a sample) crashed WindowServer: CoreAnimation unmapped
    // the backing store of a window that was being minimized within that time and the copy faulted (2026-12-06, SIGSEGV in rn_copy_from_caller).
    mach_vm_address_t a = (mach_vm_address_t)(uintptr_t)src; mach_vm_size_t sz = 0;
    vm_region_basic_info_data_64_t info; mach_msg_type_number_t cnt = VM_REGION_BASIC_INFO_COUNT_64; mach_port_t obj;
    if (mach_vm_region(mach_task_self(), &a, &sz, VM_REGION_BASIC_INFO_64, (vm_region_info_t)&info, &cnt, &obj) != KERN_SUCCESS) return NO;
    // One region must hold the whole range and be readable (a range over two regions takes the kernel copy).
    const BOOL ok = a <= (mach_vm_address_t)(uintptr_t)src && (mach_vm_address_t)(uintptr_t)src + n <= a + sz && (info.protection & VM_PROT_READ);
    return ok;
}
static BOOL rn_copy_from_caller(void *dst, const void *src, size_t n) {
    if (rn_direct_copy_ok(src, n)) { memcpy(dst, src, n); return YES; }
    vm_size_t got = 0;
    return vm_read_overwrite(mach_task_self(), (vm_address_t)src, n, (vm_address_t)dst, &got) == KERN_SUCCESS && got == n;
}
static BOOL rn_copy_to_caller(void *dst, const void *src, size_t n) {
    return vm_write(mach_task_self(), (vm_address_t)dst, (vm_offset_t)src, (mach_msg_type_number_t)n) == KERN_SUCCESS;
}
// Copies out only what the card changed. The program may write other parts of its memory while the command buffer runs: OpenGL streams vertices through one buffer with unsynchronized
// maps, and copying the whole buffer back can put the old bytes over new vertices.
static BOOL rn_copy_changed(uint8_t *dst, const uint8_t *now, uint8_t *seen, size_t n) {
    BOOL ok = YES;
    for (size_t page = 0; page < n; page += 4096) {
        const size_t end = n - page < 4096 ? n : page + 4096;
        if (!memcmp(now + page, seen + page, end - page)) continue;
        for (size_t i = page; i < end; ) {
            if (now[i] == seen[i]) { i++; continue; }
            size_t j = i + 1;                    // one past the last changed byte; equal bytes in gaps under 64 go along (a write is a system call)
            for (size_t k = j; k < end && k - j < 64; k++) if (now[k] != seen[k]) j = k + 1;
            ok = rn_copy_to_caller(dst + i, now + i, j - i) && ok;
            i = j;
        }
        memcpy(seen + page, now + page, end - page);
    }
    return ok;
}
// Only the buffers this command buffer uses are copied: in before its work, out after it, and out only if it succeeded.
+ (void)syncNoCopy:(NSSet *)used in:(BOOL)in {
    for (RedNaviMTLBuffer *x in used) {
        if (!x->userPtr || !x->b) continue;
        static unsigned said;
        uint8_t *c = rn_vk_buffer_contents(x->b);
        BOOL ok;
        if (in) {
            ok = rn_copy_from_caller(c, x->userPtr, x->len);
            if (!x->seen_) x->seen_ = malloc(x->len);
            if (x->seen_ && ok) memcpy(x->seen_, c, x->len);
            else { free(x->seen_); x->seen_ = NULL; }
        } else ok = x->seen_ ? rn_copy_changed(x->userPtr, c, x->seen_, x->len) : rn_copy_to_caller(x->userPtr, c, x->len);
        if (!ok && said++ < 20) rn_log("buffer over caller memory %p (%lu bytes): the memory cannot be %s, skipped", x->userPtr, (unsigned long)x->len, in ? "read" : "written");
    }
}
// managedDev_: a range of the card's buffer into shadow_, through a host buffer of at most 32 MB at a time.
- (BOOL)rn_readShadow:(NSUInteger)off length:(NSUInteger)n {
    rn_vk *vk = rn_vk_shared(); if (!vk || !b || !shadow_) return NO;
    if (off >= len) return YES;
    if (n > len - off) n = len - off;
    if (shbuf_) {   // straight into the CPU's copy; in an open batch the copy is only recorded, so it is run before the copy is read
        const BOOL ok = rn_vk_buffer_copy(vk, b, off, shbuf_, off, n) == 0;
        if (ok) rn_vk_batch_sync(vk);
        else { static _Atomic unsigned said; if (atomic_fetch_add(&said, 1) < 20) rn_log("Managed buffer %p in VRAM: copy from the card failed", self); }
        return ok;
    }
    // One staging buffer for the process: making one for each call cost an allocation and a mapping in the kernel every time.
    static rn_vk_buffer *t; static pthread_mutex_t tm = PTHREAD_MUTEX_INITIALIZER;
    const size_t chunk = 32u << 20;
    pthread_mutex_lock(&tm);
    if (!t && !(t = rn_vk_buffer_create(vk, chunk))) { pthread_mutex_unlock(&tm); return NO; }
    BOOL ok = YES;
    for (NSUInteger at = 0; at < n && ok; at += chunk) {
        const size_t m = n - at < chunk ? n - at : chunk;
        // In an open batch the copy is only recorded: it has to run before the host buffer is read (rn_vk_batch_sync does nothing outside one).
        if ((ok = rn_vk_buffer_copy(vk, b, off + at, t, 0, m) == 0)) { rn_vk_batch_sync(vk); memcpy((uint8_t *)shadow_ + off + at, rn_vk_buffer_contents(t), m); }
    }
    pthread_mutex_unlock(&tm);
    if (!ok) { static _Atomic unsigned said; if (atomic_fetch_add(&said, 1) < 20) rn_log("Managed buffer %p in VRAM: copy from the card failed", self); }
    return ok;
}
// The first contents of a new buffer (newBufferWithBytes:): written by the CPU where it can, else into the card's memory through host memory.
- (BOOL)rn_fill:(const void *)bytes length:(NSUInteger)n {
    if (n > len) n = len;
    uint8_t *c = rn_vk_buffer_contents(b);
    if (c) { memcpy(c, bytes, n); return YES; }
    if (managedDev_) {
        void *p = [self rn_shadow]; if (!p) return NO;
        memcpy(p, bytes, n);
        [self didModifyRange:NSMakeRange(0, n)];
        return YES;
    }
    rn_vk *vk = rn_vk_shared(); if (!vk) return NO;
    const size_t chunk = n < (32u << 20) ? n : (32u << 20);
    rn_vk_buffer *t = rn_vk_buffer_create(vk, chunk ? chunk : 1); if (!t) return NO;
    BOOL ok = YES;
    for (NSUInteger at = 0; at < n && ok; at += chunk) {
        const size_t m = n - at < chunk ? n - at : chunk;
        memcpy(rn_vk_buffer_contents(t), (const uint8_t *)bytes + at, m);
        ok = rn_vk_buffer_copy(vk, t, 0, b, at, m) == 0;
        rn_vk_batch_sync(vk);
    }
    rn_vk_buffer_destroy(vk, t);
    return ok;
}
// The CPU's copy of a Managed buffer in VRAM, made on first use. It starts as zeros, like the card's buffer: nothing is read back here, so that what the CPU wrote
// into it and has not yet announced with didModifyRange is never overwritten.
- (void *)rn_shadow {
    @synchronized (self) {
        // In a host buffer the card can read, when the budget allows: didModifyRange then costs the card's copy only, not a copy of the bytes into staging on the CPU first
        // (Geekbench Photo Filter announced about 256 MB per iteration; the CPU copy took more of the command buffer's time than the card's work).
        // Only with RN_SHBUF: these copies are wired host memory out of the kext's 2 GB for all processes, and with them Photo Filter ran out of it (image host copies failed,
        // MPS aborted on a nil texture, 2026-12-14). Without it the copy is plain mmap memory, staged through host buffers when it is sent.
        // RN_SHBUF=N: at most N MB of them in all processes' share of this one (default 512, on outside WindowServer; RN_SHBUF=0 turns it off), so that the kext's wired memory is not used up.
        static long shCap = -1; if (shCap < 0) { const char *e = getenv("RN_SHBUF"); shCap = e ? (atol(e) > 1 ? atol(e) : atol(e) == 1 ? 512 : 0) << 20 : 512l << 20; }
        const long want = len ? (long)len : 1;
        BOOL shOk = !shadow_ && !rn_is_ws() && shCap > 0;
        if (shOk && atomic_fetch_add(&g_shTotal, want) + want > shCap) { atomic_fetch_sub(&g_shTotal, want); shOk = NO; }
        if (shOk && !rn_buf_budget_take(want)) { atomic_fetch_sub(&g_shTotal, want); shOk = NO; }
        if (shOk) {
            rn_vk_buffer *hb = rn_vk_buffer_create(rn_vk_shared(), len ? len : 1);
            if (hb && rn_vk_buffer_contents(hb)) { shbuf_ = hb; __atomic_store_n(&shadow_, rn_vk_buffer_contents(hb), __ATOMIC_RELEASE); }
            else { if (hb) rn_vk_buffer_destroy(rn_vk_shared(), hb); rn_buf_budget_give(want); atomic_fetch_sub(&g_shTotal, want); }
        }
        if (!shadow_) { void *p = mmap(NULL, len ? len : 1, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0); if (p != MAP_FAILED) __atomic_store_n(&shadow_, p, __ATOMIC_RELEASE); }
        if (shadow_ && !shHashed_ && rn_msd_check() && len <= (2u << 20)) { shHash_ = rn_fnv64(shadow_, len); shHashed_ = YES; }
        return shadow_;
    }
}
// synchronizeResource, once the work before it has run: the card's bytes into the CPU's copy. What the CPU announced meanwhile goes to the card first, so the read does not undo it.
- (void)rn_synchronized {
    if (![self rn_shadow]) return;
    // Nothing on the card can have changed the buffer since the last readback: the CPU's copy is current (Geekbench Photo Filter syncs 354 MB of buffers that no kernel touched in between).
    // Switch RN_SYNC_ALWAYS reads back every time.
    static int always = -1; if (always < 0) always = getenv("RN_SYNC_ALWAYS") != NULL;
    if (!always && syncedOnce_ && !addrTaken_ && !atomic_exchange(&cardTouched_, NO)) return;
    atomic_store(&cardTouched_, NO); syncedOnce_ = YES;
    rn_vk_batch_lock();
    [RedNaviMTLBuffer rn_flushDirty:self];
    [self rn_readShadow:0 length:len];
    if (rn_msd_check() && len <= (2u << 20)) { shHash_ = rn_fnv64(shadow_, len); shHashed_ = YES; declared_ = NO; }
    rn_vk_batch_unlock();
}
- (void *)contents {
    if (userPtr) return userPtr;
    if (managedDev_ && rn_msd_check() && atomic_load(&cardTouched_) && !msdSaid_) {
        msdSaid_ = YES; static _Atomic unsigned said;
        if (atomic_fetch_add(&said, 1) < 5000) fprintf(stderr, "rnmsd contents after card write without sync: buffer %p, %lu bytes, synced before %d\n", self, (unsigned long)len, syncedOnce_);
    }
    // RN_IMPLICIT_SYNC: a Managed buffer in VRAM the card wrote since its last readback is read back when the CPU asks for its contents, as unified memory would show it
    // (Geekbench Feature Matching reads two 6 MB results this way without synchronizeResource).
    static int isync = -1; if (isync < 0) isync = getenv("RN_IMPLICIT_SYNC") != NULL;
    if (managedDev_ && isync && atomic_load(&cardTouched_)) [self rn_synchronized];
    if (managedDev_) return [self rn_shadow];
    return rn_vk_buffer_contents(b);
}
- (NSUInteger)length { return len; }
- (id<MTLDevice>)device { return dev; }
- (MTLResourceOptions)resourceOptions { return options; }
- (MTLStorageMode)storageMode { return rn_is_ws() ? MTLStorageModeShared : (MTLStorageMode)((options & MTLResourceStorageModeMask) >> MTLResourceStorageModeShift); }   // as asked for (MPS picks blits by it)
- (MTLCPUCacheMode)cpuCacheMode { return (MTLCPUCacheMode)((options & MTLResourceCPUCacheModeMask) >> MTLResourceCPUCacheModeShift); }
- (MTLHazardTrackingMode)hazardTrackingMode { return MTLHazardTrackingModeUntracked; }
- (NSUInteger)allocatedSize { return len; }
// Managed buffers in VRAM: didModifyRange only notes the range. The next command buffer that runs (or whoever reads the card's bytes first) copies all noted ranges to the card in
// its batch, so announcing costs no submit and no wait. The ranges are kept exact (merged only when they overlap or touch): the bytes between two of them are stale in the CPU's
// copy wherever a kernel wrote the card's.
static pthread_mutex_t g_dirty_mu = PTHREAD_MUTEX_INITIALIZER;
static NSMutableArray *g_dirty;                      // buffers with noted ranges, held until the copy is recorded
static _Atomic unsigned g_ndirty;
- (void)didModifyRange:(NSRange)range {
    declared_ = YES;
    if (!managedDev_ || !__atomic_load_n(&shadow_, __ATOMIC_ACQUIRE) || range.location >= len || !range.length) return;
    if (range.length > len - range.location) range.length = len - range.location;
    NSUInteger lo = range.location, hi = NSMaxRange(range);
    pthread_mutex_lock(&g_dirty_mu);
    const unsigned had = ndirty_;
    for (unsigned i = 0; i < ndirty_;) {             // take in every noted range that overlaps or touches this one (growing it can reach more of them: start over)
        if (dirty_[i].location > hi || NSMaxRange(dirty_[i]) < lo) { i++; continue; }
        lo = MIN(lo, dirty_[i].location); hi = MAX(hi, NSMaxRange(dirty_[i]));
        dirty_[i] = dirty_[--ndirty_]; i = 0;
    }
    if (ndirty_ == cdirty_) {
        const unsigned c = cdirty_ ? 2 * cdirty_ : 4;
        NSRange *p = realloc(dirty_, c * sizeof(*p));
        if (p) { dirty_ = p; cdirty_ = c; }
    }
    if (ndirty_ < cdirty_) dirty_[ndirty_++] = NSMakeRange(lo, hi - lo);
    else { static unsigned said; if (said++ < 8) rn_log("Managed buffer %p in VRAM: no memory to note a modified range", self); }
    if (!had && ndirty_) { if (!g_dirty) g_dirty = [NSMutableArray new]; [g_dirty addObject:self]; atomic_fetch_add(&g_ndirty, 1); }
    pthread_mutex_unlock(&g_dirty_mu);
}
// The noted ranges of one buffer, or of all (one nil), to the card. Inside an open batch the copies are only recorded, from a host buffer of the process that is not written again
// before the batch has run; outside one they are submitted and waited for. Everything is under the batch lock, so no other work can start between taking the ranges and recording them.
+ (void)rn_flushDirty:(RedNaviMTLBuffer *)one {
    rn_vk *vk = rn_vk_shared(); if (!vk) return;
    NSMutableArray *taken = [NSMutableArray new];    // released after both locks (a buffer's dealloc must not run inside)
    rn_vk_batch_lock();
    if (atomic_load(&g_ndirty)) {
        // Host staging in chunks of 32 MB, up to 16 of them (made when first needed): a large announced range fills several chunks in one batch instead of waiting for the card
        // each time one is full (Geekbench Photo Filter announced about 256 MB per iteration: eight waits that doubled the command buffer's span).
        enum { NCHUNK = 16 };
        static rn_vk_buffer *tc[NCHUNK]; static unsigned ci; static size_t used;
        const size_t chunk = 32u << 20;
        rn_vk_buffer *t;
        NSRange **ranges = NULL; unsigned *counts = NULL;
        pthread_mutex_lock(&g_dirty_mu);
        if (one) { if (one->ndirty_) [taken addObject:one]; }
        else [taken addObjectsFromArray:g_dirty];
        if (taken.count) { ranges = calloc(taken.count, sizeof(*ranges)); counts = calloc(taken.count, sizeof(*counts)); }
        if (ranges && counts) {
            for (NSUInteger i = 0; i < taken.count; i++) {
                RedNaviMTLBuffer *x = taken[i];
                ranges[i] = x->dirty_; counts[i] = x->ndirty_; x->dirty_ = NULL; x->ndirty_ = x->cdirty_ = 0;
                if (one) [g_dirty removeObjectIdenticalTo:x];
                atomic_fetch_sub(&g_ndirty, 1);
            }
            if (!one) [g_dirty removeAllObjects];
        }
        pthread_mutex_unlock(&g_dirty_mu);
        if (ranges && counts && taken.count) {
            if (used || ci) { rn_vk_batch_sync(vk); used = 0; ci = 0; }        // copies recorded earlier from the host chunks run before they are filled again
            if (!tc[0]) tc[0] = rn_vk_buffer_create(vk, chunk);
            t = tc[0];
            for (NSUInteger i = 0; i < taken.count; i++) {
                RedNaviMTLBuffer *x = taken[i];
                BOOL ok = t != NULL, recorded = NO;
                if (x->shbuf_) {     // the CPU's copy is a host buffer the card reads: no staging
                    ok = YES;
                    for (unsigned r = 0; r < counts[i] && ok; r++) {
                        const NSUInteger off = ranges[i][r].location, m = ranges[i][r].length;
                        if (!rn_vk_batch_buffer_copy(vk, x->shbuf_, off, x->b, off, m)) recorded = YES;
                        else if ((ok = rn_vk_buffer_copy(vk, x->shbuf_, off, x->b, off, m) == 0)) rn_vk_batch_sync(vk);
                    }
                    counts[i] = 0;
                }
                for (unsigned r = 0; r < counts[i] && ok; r++)
                    for (NSUInteger at = 0; at < ranges[i][r].length && ok;) {
                        if (used >= chunk) {     // the next chunk, or, when all are in use (or one cannot be made), wait for the card and start over
                            if (ci + 1 < NCHUNK && (tc[ci + 1] || (tc[ci + 1] = rn_vk_buffer_create(vk, chunk)))) ci++;
                            else { rn_vk_batch_sync(vk); ci = 0; }
                            t = tc[ci]; used = 0;
                        }
                        const NSUInteger off = ranges[i][r].location + at, m = MIN(ranges[i][r].length - at, chunk - used);
                        memcpy((uint8_t *)rn_vk_buffer_contents(t) + used, (uint8_t *)x->shadow_ + off, m);
                        if (!rn_vk_batch_buffer_copy(vk, t, used, x->b, off, m)) recorded = YES;
                        else if ((ok = rn_vk_buffer_copy(vk, t, used, x->b, off, m) == 0)) rn_vk_batch_sync(vk);     // if it was recorded after all (batching off, a pass open): run it now
                        used = (used + m + 255) & ~(size_t)255; at += m;
                    }
                if (recorded) [rn_batch_keep() addObject:x];     // the card's buffer lives until the batch has run
                if (!ok) { static unsigned said; if (said++ < 20) rn_log("Managed buffer %p in VRAM: copy to the card failed", x); }
                free(ranges[i]);
            }
        }
        free(ranges); free(counts);
    }
    rn_vk_batch_unlock();
}
- (NSString *)label { return label_; }
- (void)setLabel:(NSString *)l { label_ = [l copy]; }
- (id<MTLHeap>)heap { return heap_; }
- (NSUInteger)heapOffset { return heapOffset_; }
- (BOOL)isAliasable { return aliasable_; }
// MetalPerformanceShaders keeps the buffers of its temporary tensors and makes them aliasable when it is done with them, so that the heap's memory serves the next ones. Without
// that every temporary buffer kept its own memory and Geekbench's Background Blur used up what the kext may wire (2 GB).
- (void)makeAliasable {
    if (!heap_ || aliasable_) return;
    aliasable_ = YES;
    if (placed_) { placed_ = NO; [heap_ rn_unplace:(__bridge void *)self at:heapOffset_]; }
    [heap_ rn_aliased:self];
}
- (MTLPurgeableState)setPurgeableState:(MTLPurgeableState)state { return MTLPurgeableStateNonVolatile; }
- (BOOL)isComplete { return YES; }
- (BOOL)isWriteComplete { return YES; }
- (void)waitUntilComplete {}
@end

// Textures (docs/M6_METAL_ON_RADV.md): 2D, one level, one sample, in RADV memory with a host copy that is kept in step at the borders of each dispatch (rn_vk_image). A texture made
// from an IOSurface is a copy too, made at each command buffer: RADV cannot import host memory.
static int rn_vk_format_of(MTLPixelFormat pf) {
    switch (pf) {
    case MTLPixelFormatRGBA8Unorm: return RN_VK_RGBA8;
    case MTLPixelFormatBGRA8Unorm: return RN_VK_BGRA8;
    case MTLPixelFormatRGBA8Unorm_sRGB: return RN_VK_RGBA8_SRGB;
    case MTLPixelFormatRGB10A2Unorm: return RN_VK_RGB10A2;
    case MTLPixelFormatBGR10A2Unorm: return RN_VK_BGR10A2;
    case MTLPixelFormatRG16Float: return RN_VK_RG16F;
    case MTLPixelFormatR16Unorm: return RN_VK_R16;
    case MTLPixelFormatRG16Unorm: return RN_VK_RG16;
    case MTLPixelFormatRGBA16Unorm: return RN_VK_RGBA16;
    case MTLPixelFormatBGRA8Unorm_sRGB: return RN_VK_BGRA8_SRGB;
    case MTLPixelFormatR8Unorm: return RN_VK_R8;
    case MTLPixelFormatA8Unorm: return RN_VK_A8;
    case MTLPixelFormatRG8Unorm: return RN_VK_RG8;
    case MTLPixelFormatR16Float: return RN_VK_R16F;
    case MTLPixelFormatRGBA16Float: return RN_VK_RGBA16F;
    case MTLPixelFormatR32Float: return RN_VK_R32F;
    case MTLPixelFormatRG32Float: return RN_VK_RG32F;
    case MTLPixelFormatRGBA32Float: return RN_VK_RGBA32F;
    case MTLPixelFormatR32Uint: return RN_VK_R32U;
    case MTLPixelFormatR32Sint: return RN_VK_R32I;
    case MTLPixelFormatRGBA8Uint: return RN_VK_RGBA8U;
    case MTLPixelFormatRG16Uint: return RN_VK_RG16U;      // QuartzCore's backdrop luma (macOS 26)
    case MTLPixelFormatRGBA32Uint: return RN_VK_RGBA32U;  // VideoToolbox on macOS 15 writes four BGRA texels at a time through it
    // the rest of the integer and signed formats: programs drawn with OpenGL use them for data (Firefox: RGBA32Sint and RGBA8Sint)
    case MTLPixelFormatR8Uint: return RN_VK_R8U;
    case MTLPixelFormatR8Sint: return RN_VK_R8I;
    case MTLPixelFormatR8Snorm: return RN_VK_R8S;
    case MTLPixelFormatR16Uint: return RN_VK_R16U;
    case MTLPixelFormatR16Sint: return RN_VK_R16I;
    case MTLPixelFormatR16Snorm: return RN_VK_R16S;
    case MTLPixelFormatRG8Uint: return RN_VK_RG8U;
    case MTLPixelFormatRG8Sint: return RN_VK_RG8I;
    case MTLPixelFormatRG8Snorm: return RN_VK_RG8S;
    case MTLPixelFormatRG16Sint: return RN_VK_RG16I;
    case MTLPixelFormatRG16Snorm: return RN_VK_RG16S;
    case MTLPixelFormatRGBA8Sint: return RN_VK_RGBA8I;
    case MTLPixelFormatRGBA8Snorm: return RN_VK_RGBA8S;
    case MTLPixelFormatRGB10A2Uint: return RN_VK_RGB10A2U;
    case MTLPixelFormatRG11B10Float: return RN_VK_RG11B10F;
    case MTLPixelFormatRG32Uint: return RN_VK_RG32U;
    case MTLPixelFormatRG32Sint: return RN_VK_RG32I;
    case MTLPixelFormatRGBA16Uint: return RN_VK_RGBA16U;
    case MTLPixelFormatRGBA16Sint: return RN_VK_RGBA16I;
    case MTLPixelFormatRGBA16Snorm: return RN_VK_RGBA16S;
    case MTLPixelFormatRGBA32Sint: return RN_VK_RGBA32I;
    default: return 0;
    }
}

// Depth and stencil formats are images of the card only (rn_vk_depth). Depth24Unorm_Stencil8 and Stencil8 are kept in a 32 bit float depth with stencil, which holds more.
static int rn_depth_format_of(MTLPixelFormat pf) {
    switch (pf) {
    case MTLPixelFormatDepth16Unorm: return RN_VK_D16;
    case MTLPixelFormatDepth32Float: return RN_VK_D32;
    case MTLPixelFormatDepth32Float_Stencil8: case MTLPixelFormatDepth24Unorm_Stencil8: case MTLPixelFormatStencil8: return RN_VK_D32S8;
    default: return 0;
    }
}

@class RedNaviMTLBuffer;
// Zero-copy images parked for the next texture over the same IOSurface. Making one is a kernel call that wires the surface's pages and maps them (about 1 ms or more, on the main thread of
// WindowServer: Core Animation makes a texture from the same flattened-layer surfaces again and again while a window moves). A texture that goes parks its image with the surface retained,
// and the next one over the same surface, plane and size takes it. At most 64 entries and 384 MB. Surfaces are compared by ID, not by pointer: a process gets a new IOSurfaceRef each time
// it looks up a surface of another one (75 objects for 9 surfaces in 3 s of a Discord screen share, 2026-12-23), so a comparison of pointers never found the video frames and every one was
// imported again. The parked entry keeps the surface alive, so its ID cannot pass to another surface meanwhile.
static void rn_park_touch(void);
typedef struct { IOSurfaceRef surf; IOSurfaceID id; size_t plane, w, h; int fmt; uint8_t *base; size_t bytes; rn_vk_image *img; uint64_t used; } RNZcPark;
static RNZcPark g_zcp[64]; static pthread_mutex_t g_zcp_mu = PTHREAD_MUTEX_INITIALIZER; static uint64_t g_zcp_tick; static _Atomic uint64_t g_zcp_hit, g_zcp_miss;
static size_t g_zcp_bytes;
static rn_vk_image *rn_zc_take(IOSurfaceRef io, size_t plane, size_t w, size_t h, int fmt, uint8_t *base) {
    rn_vk_image *r = NULL; IOSurfaceRef rel = NULL; const IOSurfaceID sid = IOSurfaceGetID(io);
    pthread_mutex_lock(&g_zcp_mu);
    for (int i = 0; i < 64; i++) if (g_zcp[i].img && g_zcp[i].id == sid && g_zcp[i].plane == plane && g_zcp[i].w == w && g_zcp[i].h == h && g_zcp[i].fmt == fmt && g_zcp[i].base == base) {
        r = g_zcp[i].img; rel = g_zcp[i].surf; g_zcp_bytes -= g_zcp[i].bytes; memset(&g_zcp[i], 0, sizeof g_zcp[i]); break;
    }
    pthread_mutex_unlock(&g_zcp_mu);
    if (rel) CFRelease(rel);
    atomic_fetch_add(r ? &g_zcp_hit : &g_zcp_miss, 1);
    return r;
}
static void rn_zc_park(IOSurfaceRef io, size_t plane, size_t w, size_t h, int fmt, uint8_t *base, size_t bytes, rn_vk_image *img) {
    RNZcPark out[64]; unsigned nout = 0;
    pthread_mutex_lock(&g_zcp_mu);
    int slot = -1;
    for (int i = 0; i < 64; i++) if (!g_zcp[i].img) { slot = i; break; }
    while ((slot < 0 || g_zcp_bytes + bytes > ((size_t)192 << 20)) && nout < 64) {      // the least recently parked goes
        int old = -1; for (int i = 0; i < 64; i++) if (g_zcp[i].img && (old < 0 || g_zcp[i].used < g_zcp[old].used)) old = i;
        if (old < 0) break;
        out[nout++] = g_zcp[old]; g_zcp_bytes -= g_zcp[old].bytes; memset(&g_zcp[old], 0, sizeof g_zcp[old]); if (slot < 0) slot = old;
    }
    if (slot >= 0) { CFRetain(io); g_zcp[slot] = (RNZcPark){io, IOSurfaceGetID(io), plane, w, h, fmt, base, bytes, img, ++g_zcp_tick}; g_zcp_bytes += bytes; img = NULL; }
    pthread_mutex_unlock(&g_zcp_mu);
    for (unsigned i = 0; i < nout; i++) { rn_vk_image_destroy(rn_vk_shared(), out[i].img); CFRelease(out[i].surf); }
    if (img) rn_vk_image_destroy(rn_vk_shared(), img);
    rn_park_touch();
}
// The card's VRAM image of a surface (the copy-on-the-card path, rn_zc_gpucopy_for) kept for the next texture over the same surface. Core Animation makes a new texture over a window's
// backing store again and again; each started with an empty image and copied the whole surface in (131 copies, 1 GB in 5 s while a window minimized, 2026-12-08). The image is parked with the surface's seed
// it matched; the next texture over the same surface takes it, and rn_shadow_load copies only if the seed moved. At most 32 entries and 768 MB of VRAM.
typedef struct { IOSurfaceRef surf; IOSurfaceID id; size_t plane, w, h; int fmt; NSUInteger usage; rn_vk_image *img; uint32_t seed; size_t bytes; uint64_t used; } RNVcPark;
static RNVcPark g_vcp[64]; static pthread_mutex_t g_vcp_mu = PTHREAD_MUTEX_INITIALIZER; static uint64_t g_vcp_tick; static size_t g_vcp_bytes; static _Atomic uint64_t g_vcp_hit;
static rn_vk_image *rn_vc_take(IOSurfaceRef io, size_t plane, size_t w, size_t h, int fmt, NSUInteger usage, uint32_t *seed) {
    rn_vk_image *r = NULL; IOSurfaceRef rel = NULL; const IOSurfaceID sid = IOSurfaceGetID(io);
    pthread_mutex_lock(&g_vcp_mu);
    for (int i = 0; i < 64; i++) if (g_vcp[i].img && g_vcp[i].id == sid && g_vcp[i].plane == plane && g_vcp[i].w == w && g_vcp[i].h == h && g_vcp[i].fmt == fmt && g_vcp[i].usage == usage) {
        r = g_vcp[i].img; *seed = g_vcp[i].seed; rel = g_vcp[i].surf; g_vcp_bytes -= g_vcp[i].bytes; memset(&g_vcp[i], 0, sizeof g_vcp[i]); break;
    }
    pthread_mutex_unlock(&g_vcp_mu);
    if (rel) CFRelease(rel);
    if (r) atomic_fetch_add(&g_vcp_hit, 1);
    return r;
}
static void rn_vc_park(IOSurfaceRef io, size_t plane, size_t w, size_t h, int fmt, NSUInteger usage, uint32_t seed, size_t bytes, rn_vk_image *img) {
    RNVcPark out[64]; unsigned nout = 0;
    pthread_mutex_lock(&g_vcp_mu);
    int slot = -1;
    for (int i = 0; i < 64; i++) if (!g_vcp[i].img) { slot = i; break; }
    while ((slot < 0 || g_vcp_bytes + bytes > ((size_t)512 << 20)) && nout < 64) {
        int old = -1; for (int i = 0; i < 64; i++) if (g_vcp[i].img && (old < 0 || g_vcp[i].used < g_vcp[old].used)) old = i;
        if (old < 0) break;
        out[nout++] = g_vcp[old]; g_vcp_bytes -= g_vcp[old].bytes; memset(&g_vcp[old], 0, sizeof g_vcp[old]); if (slot < 0) slot = old;
    }
    if (slot >= 0) { CFRetain(io); g_vcp[slot] = (RNVcPark){io, IOSurfaceGetID(io), plane, w, h, fmt, usage, img, seed, bytes, ++g_vcp_tick}; g_vcp_bytes += bytes; img = NULL; }
    pthread_mutex_unlock(&g_vcp_mu);
    for (unsigned i = 0; i < nout; i++) { rn_vk_image_destroy(rn_vk_shared(), out[i].img); CFRelease(out[i].surf); }
    if (img) rn_vk_image_destroy(rn_vk_shared(), img);
    rn_park_touch();
}
// Host buffers over unaligned IOSurface planes (e.g. VideoToolbox x420/420v plane 1) kept for the next texture over the same surface so WindowServer does not wire/unmap pages and flush the GPU on every frame.
typedef struct { IOSurfaceRef surf; IOSurfaceID id; size_t plane; void *base; size_t bytes; rn_vk_buffer *buf; uint64_t used; } RNHbPark;
static RNHbPark g_hbp[128]; static pthread_mutex_t g_hbp_mu = PTHREAD_MUTEX_INITIALIZER; static uint64_t g_hbp_tick; static size_t g_hbp_bytes; static _Atomic uint64_t g_hbp_hit, g_hbp_miss;
static rn_vk_buffer *rn_hb_take(IOSurfaceRef io, size_t plane, void *base, size_t bytes) {
    rn_vk_buffer *r = NULL; IOSurfaceRef rel = NULL; const IOSurfaceID sid = IOSurfaceGetID(io);
    pthread_mutex_lock(&g_hbp_mu);
    for (int i = 0; i < 128; i++) if (g_hbp[i].buf && g_hbp[i].id == sid && g_hbp[i].plane == plane && g_hbp[i].base == base && g_hbp[i].bytes == bytes) {
        r = g_hbp[i].buf; rel = g_hbp[i].surf; g_hbp_bytes -= g_hbp[i].bytes; memset(&g_hbp[i], 0, sizeof g_hbp[i]); break;
    }
    pthread_mutex_unlock(&g_hbp_mu);
    if (rel) CFRelease(rel);
    atomic_fetch_add(r ? &g_hbp_hit : &g_hbp_miss, 1);
    return r;
}
static void rn_hb_park(IOSurfaceRef io, size_t plane, void *base, size_t bytes, rn_vk_buffer *buf) {
    RNHbPark out[128]; unsigned nout = 0;
    pthread_mutex_lock(&g_hbp_mu);
    int slot = -1;
    for (int i = 0; i < 128; i++) if (!g_hbp[i].buf) { slot = i; break; }
    while ((slot < 0 || g_hbp_bytes + bytes > ((size_t)512 << 20)) && nout < 128) {
        int old = -1; for (int i = 0; i < 128; i++) if (g_hbp[i].buf && (old < 0 || g_hbp[i].used < g_hbp[old].used)) old = i;
        if (old < 0) break;
        out[nout++] = g_hbp[old]; g_hbp_bytes -= g_hbp[old].bytes; memset(&g_hbp[old], 0, sizeof g_hbp[old]); if (slot < 0) slot = old;
    }
    if (slot >= 0) { CFRetain(io); g_hbp[slot] = (RNHbPark){io, IOSurfaceGetID(io), plane, base, bytes, buf, ++g_hbp_tick}; g_hbp_bytes += bytes; buf = NULL; }
    pthread_mutex_unlock(&g_hbp_mu);
    if (nout || buf) {
        rn_vk *vk = rn_vk_shared();
        if (vk) rn_vk_batch_sync(vk);
        for (unsigned i = 0; i < nout; i++) { rn_vk_buffer_destroy(vk, out[i].buf); CFRelease(out[i].surf); }
        if (buf) rn_vk_buffer_destroy(vk, buf);
    }
    rn_park_touch();
}
static _Atomic uint64_t g_park_gen;
static _Atomic int g_park_timer_armed;
static int rn_park_drain(rn_vk *vk) {
    if (!vk) return 0;
    RNZcPark zout[64]; unsigned nz = 0;
    pthread_mutex_lock(&g_zcp_mu);
    for (int i = 0; i < 64; i++) if (g_zcp[i].img) { zout[nz++] = g_zcp[i]; memset(&g_zcp[i], 0, sizeof g_zcp[i]); }
    g_zcp_bytes = 0;
    pthread_mutex_unlock(&g_zcp_mu);
    RNVcPark vout[64]; unsigned nv = 0;
    pthread_mutex_lock(&g_vcp_mu);
    for (int i = 0; i < 64; i++) if (g_vcp[i].img) { vout[nv++] = g_vcp[i]; memset(&g_vcp[i], 0, sizeof g_vcp[i]); }
    g_vcp_bytes = 0;
    pthread_mutex_unlock(&g_vcp_mu);
    RNHbPark hout[128]; unsigned nh = 0;
    pthread_mutex_lock(&g_hbp_mu);
    for (int i = 0; i < 128; i++) if (g_hbp[i].buf) { hout[nh++] = g_hbp[i]; memset(&g_hbp[i], 0, sizeof g_hbp[i]); }
    g_hbp_bytes = 0;
    pthread_mutex_unlock(&g_hbp_mu);
    for (unsigned i = 0; i < nz; i++) { rn_vk_image_destroy_direct(vk, zout[i].img); CFRelease(zout[i].surf); }
    for (unsigned i = 0; i < nv; i++) { rn_vk_image_destroy_direct(vk, vout[i].img); CFRelease(vout[i].surf); }
    for (unsigned i = 0; i < nh; i++) { rn_vk_buffer_destroy_direct(vk, hout[i].buf); CFRelease(hout[i].surf); }
    return (nz + nv + nh) != 0;
}
static void rn_park_idle_check(void *ctx) {
    (void)ctx;
    const uint64_t g0 = atomic_load(&g_park_gen);
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 10000000000ll), dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
        if (atomic_load(&g_park_gen) == g0) {
            rn_vk *vk = rn_vk_shared();
            if (vk) { rn_vk_batch_sync(vk); rn_park_drain(vk); }
            atomic_store(&g_park_timer_armed, 0);
        } else {
            rn_park_idle_check(NULL);
        }
    });
}
static void rn_park_touch(void) {
    atomic_fetch_add(&g_park_gen, 1);
    int expected = 0;
    if (atomic_compare_exchange_strong(&g_park_timer_armed, &expected, 1)) rn_park_idle_check(NULL);
}
@interface RedNaviMTLTexture : NSObject {
@public
    RedNaviMTLBuffer *srcBuf;                        // a texture made inside a buffer (client storage): the buffer's rows are copied into the host copy before each command buffer that uses it
    NSUInteger srcOff, srcBpr;
    uint8_t *srcRaw;                                 // or client memory (newTiledTextureWithBytesNoCopy:...): the first texel's address, read the same way
    void *srcBase; NSUInteger srcLen; void (^srcDealloc)(void *, NSUInteger);
    rn_vk_image *img;
    rn_vk_depth *dep;                                // a depth or stencil texture: no image, no host copy
    id<MTLDevice> dev;
    MTLPixelFormat pf;
    NSUInteger w, h, d;                              // d: depth of a 3D texture, else 1
    MTLTextureType ttype;                            // the type asked for; a 1D texture is a one-row image, a 1D array a 2D array of one-row slices (RN_LAYERED)
    NSUInteger alen;                                 // set (1 or the array length) for the 1D types only: a zero ttype is also MTLTextureType1D
    NSUInteger levels_;                              // mipmap levels of the image (1 when the type or format has none here)
    NSUInteger samples_;                             // sample count: more than 1 for a 2D multisample texture (a multisample Vulkan image)
    unsigned texel;
    MTLTextureUsage usage_;
    NSString *label_;
    IOSurfaceRef surf;
    BOOL counted_;
    BOOL shareable_;                              // made by newSharedTextureWithDescriptor: or from a shared texture handle
    uint64_t site_;
    uint32_t surfSeed;                            // the surface's seed when the image and the surface last agreed: an unchanged surface is not copied again
    BOOL displayScan;                             // one of CoreDisplay's scanout surfaces (IOSurfaceName "CoreDisplay Scanout"): its render passes go straight into the display's own memory
    BOOL zeroCopy;                                // the image is the IOSurface's own memory (rn_vk_image_from_host): no copy in either direction
    int zfmt_;                                    // zero copy: what the image was made with, to park it when the texture goes (rn_zc_park)
    uint8_t *zbase_;
    size_t zbytes_;
    uint32_t cardSeed;                            // shadow textures: the surface's seed when the card's image last matched the surface (after a copy in, or after our own copy back and seed bump)
    rn_vk_buffer *hbuf;                           // outside WindowServer, a surface whose pitch the card cannot use as an image: the card copies between its pages (this buffer) and img, rows of hpitch bytes
    void *hbase_;
    size_t hbytes_;
    size_t hpitch;
    size_t hoff;                                   // where the surface's rows start in hbuf (a plane need not start on a page)
    BOOL cardValid;                               // cardSeed means something: the card's image is the surface's content as of that seed
    rn_vk_image *shadow;                          // see rn_zc_gpucopy: the image over the surface's pages; img stays in VRAM and the card copies between the two around a command buffer
    NSUInteger surfPlane;                         // the plane of a multi-planar surface this texture shows (0 for the others)                               // set for a texture made from an IOSurface: copied in and out at the borders of a command buffer
    RedNaviMTLTexture *parent;                       // a texture view: the texture it is a view of (it shares its image, memory and host copy)
    MTLTextureSwizzleChannels swz;
    atomic_int queued_;                           // command buffers that use this texture (a root, not a view), were committed and have not run yet
}
- (instancetype)initWithDevice:(id<MTLDevice>)d descriptor:(MTLTextureDescriptor *)desc;
- (instancetype)initWithDevice:(id<MTLDevice>)d descriptor:(MTLTextureDescriptor *)desc iosurface:(IOSurfaceRef)io plane:(NSUInteger)plane;
- (void)syncFromSurface;
- (void)syncFromBuffer;
- (void)rn_clientMips;
- (void)rn_bufferToImage:(BOOL)inBatch;
- (void)rn_imageToBuffer:(BOOL)inBatch;
- (void)syncToSurface;
- (RedNaviMTLTexture *)viewWithPixelFormat:(MTLPixelFormat)pf swizzle:(const MTLTextureSwizzleChannels *)sw;
- (RedNaviMTLTexture *)viewWithPixelFormat:(MTLPixelFormat)pf swizzle:(const MTLTextureSwizzleChannels *)sw levels:(NSRange)lv;
- (RedNaviMTLTexture *)viewWithPixelFormat:(MTLPixelFormat)pf swizzle:(const MTLTextureSwizzleChannels *)sw levels:(NSRange)lv slices:(NSRange)sl asType:(MTLTextureType)type;
@end
static MTLSharedTextureHandle *rn_shared_texture_handle_of(RedNaviMTLTexture *t);
// A commit returns before its command buffer has run (the bodies run on one serial queue). Metal's rule is that a committed command buffer sees the textures as they were when it was
// committed, so a host access to a texture (replaceRegion, getBytes) waits until the command buffers that use it have run. Without the wait a client that draws with a texture, commits
// and writes the next picture into the same texture got the new pixels in the old frame. The wait ends when the card's work is done, before the completion handlers, and gives up after
// two seconds: a handler that needs a lock the waiting thread holds must not stop both for good.
static pthread_mutex_t g_texq_mu = PTHREAD_MUTEX_INITIALIZER; static pthread_cond_t g_texq_cv = PTHREAD_COND_INITIALIZER;
static void *g_commit_key = &g_commit_key;      // set on the commit queue
static void rn_tex_wait_idle(RedNaviMTLTexture *t) {
    RedNaviMTLTexture *r = t->parent ? t->parent : t;
    if (atomic_load(&r->queued_) <= 0 || dispatch_get_specific(g_commit_key) == g_commit_key) return;
    struct timespec until; clock_gettime(CLOCK_REALTIME, &until); until.tv_sec += 2;
    int rc = 0;
    pthread_mutex_lock(&g_texq_mu);
    while (atomic_load(&r->queued_) > 0 && rc == 0) rc = pthread_cond_timedwait(&g_texq_cv, &g_texq_mu, &until);
    pthread_mutex_unlock(&g_texq_mu);
    static atomic_uint waits, late;
    const unsigned n = atomic_fetch_add(&waits, 1);
    if (rc) { if (atomic_fetch_add(&late, 1) < 20) rn_log("texture %lux%lu: a host access did not wait for the command buffers that use it (2 s passed)", (unsigned long)r->w, (unsigned long)r->h); }
    else if (n < 8 || n % 1000 == 0) rn_log("texture %lux%lu: host access waited for a committed command buffer (%u such waits so far)", (unsigned long)r->w, (unsigned long)r->h, n + 1);
}
// The rows of a texture's host copy: a 2D array keeps its slices one after the other, so a blit to slice s is one to rows s * h and on.
// A cube texture is kept as a 2D array of six faces, so that it can be made, filled face by face and read back (Maps' ground textures are cubes). Sampling it as a cube in a shader is not done yet.
// A 1D array is a 2D array of slices one row high. RADV samples a 1D array as a 2D array (x, layer); kept as one 2D image with a row per slice, every sample read slice 0, and SkyLight's
// colour correction (a texture1d_array LUT, one curve per slice) applied its "to linear" curve twice: screen captures and recordings came out dark (2026-12-21).
#define RN_LAYERED(tt) ((tt) == MTLTextureType2DArray || (tt) == MTLTextureTypeCube || (tt) == MTLTextureType1DArray || (tt) == MTLTextureTypeCubeArray)
static NSUInteger rn_tex_rows(RedNaviMTLTexture *t) { return RN_LAYERED(t->ttype) ? t->h * t->d : t->h; }
static BOOL rn_slice_rows(RedNaviMTLTexture *t, NSUInteger slice, MTLOrigin *o) {
    if (!t) return NO;
    if (RN_LAYERED(t->ttype) && slice < t->d) { o->y += slice * t->h; return YES; }
    return NO;
}
// Mipmap levels (2026-11-22): the image has them, the host copy keeps them level after level (rn_vk_image_level_offset). Level l is width >> l by height >> l (at least 1), with every slice of
// an array and depth >> l slices of a 3D texture; its rows are packed (a zero-copy IOSurface texture has one level).
static NSUInteger rn_lvl(NSUInteger v, NSUInteger l) { v >>= l; return v ? v : 1; }
static NSUInteger rn_lvl_depth(RedNaviMTLTexture *t, NSUInteger l) { return RN_LAYERED(t->ttype) ? t->d : rn_lvl(t->d, l); }
static uint8_t *rn_level_host(RedNaviMTLTexture *t, rn_vk_image *im, NSUInteger level, size_t *pitch) {
    uint8_t *p = rn_vk_image_staging(im);
    *pitch = level ? rn_lvl(t->w, level) * t->texel : rn_vk_image_row_bytes(im);   // a view's level 0 is its own first level, as wide as the view
    return p + rn_vk_image_level_offset(im, (uint32_t)level);
}
static BOOL rn_slice_rows_l(RedNaviMTLTexture *t, NSUInteger slice, NSUInteger level, MTLOrigin *o) {
    if (!level) return rn_slice_rows(t, slice, o);
    if (t && RN_LAYERED(t->ttype) && slice < t->d) { o->y += slice * rn_lvl(t->h, level); return YES; }
    return NO;
}
// Multisampling (Chromium's Graphite and Dawn ask for it on every page): a 2D multisample texture is a Vulkan image with that many samples (rn_vk_image_create_ms), pipelines with
// rasterSampleCount > 1 rasterize with that many samples, and the multisample resolve store action resolves on the card after the pass. The sample counts offered are the ones RADV
// renders and samples (supportsTextureSampleCount:). Shaders read the samples with texture2d_ms (the translator's dim flag RN_AIR_DIM_MS).
static BOOL rn_sample_count_ok(NSUInteger n) { if (n == 1) return YES; rn_vk *vk = rn_vk_shared(); return vk && n <= 64 && !(n & (n - 1)) && (rn_vk_sample_counts(vk) & n); }
// Rendering straight into a surface's pages (zero copy) made Chromium's pages flicker while scrolling: the surface changed for as long as the card was drawing into it. Outside WindowServer
// the card now draws into an image in VRAM and copies it to the surface at the end of the same submit (the shadow ivar). RN_ZC_DIRECT=1 draws straight into the surface, for comparison.
static BOOL rn_zc_gpucopy_any(void) { static int v = -1; if (v < 0) v = getenv("RN_ZC_DIRECT") == NULL; return v; }
// WindowServer: only the big surfaces (a window's backing store: 800 000 pixels or more), and only with the file /Users/Shared/rednavi-wsgpucopy (experiment). A pass over a window's texture in host memory
// reads it over the PCIe link every time (a full screen window about 1.2 ms a pass: the 2048x1088 passes of a minimize animation); a copy on the card first makes the reads local. Small surfaces
// stay as they are: a copy for each of the hundreds a frame had them cost more than they gained (first try, 2026-12-07).
static BOOL rn_zc_gpucopy_for(size_t w, size_t h) {
    static int ws = -1; if (ws < 0) ws = rn_is_ws() ? (access("/Users/Shared/rednavi-wsgpucopy", F_OK) == 0 ? 1 : 0) : 2;
    return rn_zc_gpucopy_any() && (ws == 2 || (ws == 1 && w * h >= 800000));
}
static BOOL rn_zc_gpucopy(void) { return rn_zc_gpucopy_any() && !rn_is_ws(); }
@implementation RedNaviMTLTexture
+ (void)load { class_addProtocol(self, @protocol(MTLTexture)); class_addProtocol(self, @protocol(MTLResource)); }
- (instancetype)initWithDevice:(id<MTLDevice>)d descriptor:(MTLTextureDescriptor *)desc prebuiltImage:(rn_vk_image *)pre {
    if (!(self = [super init])) return nil;
    const BOOL is3d = desc.textureType == MTLTextureType3D;
    const BOOL is2da = RN_LAYERED(desc.textureType);   // OpenGL's GL_TEXTURE_2D_ARRAY (kitty's glyph atlas): the slices are kept like the depth of a 3D texture
    const BOOL is1d = desc.textureType == MTLTextureType1D || desc.textureType == MTLTextureType1DArray || desc.textureType == MTLTextureTypeTextureBuffer;
    const BOOL isms = desc.textureType == MTLTextureType2DMultisample;
    ttype = desc.textureType; samples_ = isms && desc.sampleCount > 1 ? desc.sampleCount : 1; alen = desc.textureType == MTLTextureType1DArray ? (desc.arrayLength ? desc.arrayLength : 1) : 1;
    if ((desc.textureType != MTLTextureType2D && !isms && !is3d && !is1d && !is2da) || (desc.arrayLength > 1 && !is2da) || (desc.sampleCount > 1 && !isms) || (!is3d && desc.depth > 1)) {
        rn_log("texture: only plain 2D textures are supported (type %ld, array %lu, samples %lu)", (long)desc.textureType, (unsigned long)desc.arrayLength, (unsigned long)desc.sampleCount);
        return nil;
    }
    levels_ = 1;
    const int df = rn_depth_format_of(desc.pixelFormat);
    if (!pre && df && (desc.textureType == MTLTextureType2D || isms) && ((desc.usage & MTLTextureUsageRenderTarget) || !(desc.usage & MTLTextureUsageShaderRead))) {
        rn_vk *dvk = rn_vk_shared();
        dep = dvk ? rn_vk_depth_create_ms(dvk, df, (uint32_t)desc.width, (uint32_t)desc.height, (uint32_t)samples_) : NULL;
        if (!dep) { rn_log("depth texture %lux%lu pixel format %lu: not supported (type %ld, %s)", (unsigned long)desc.width, (unsigned long)desc.height, (unsigned long)desc.pixelFormat, (long)desc.textureType, dvk ? "no depth image on the card" : "RADV is not available"); return nil; }
        dev = d; pf = desc.pixelFormat; w = desc.width; h = desc.height; self->d = 1; usage_ = desc.usage; texel = 4;
        site_ = rn_site_enter('T');
        return self;
    }
    const int f = df ? (df == RN_VK_D16 ? RN_VK_R16 : RN_VK_R32F) : rn_vk_format_of(desc.pixelFormat);
    rn_vk *vk = f ? rn_vk_shared() : NULL;
    const NSUInteger rows = is1d ? 1 : desc.height;
    const NSUInteger slices = is3d ? desc.depth : desc.textureType == MTLTextureTypeCube ? 6 : desc.textureType == MTLTextureTypeCubeArray ? 6 * (desc.arrayLength ? desc.arrayLength : 1) : is2da ? (desc.arrayLength ? desc.arrayLength : 1) : 1;
    const NSUInteger askLevels = desc.mipmapLevelCount > 1 && !is1d && !isms ? desc.mipmapLevelCount : 1;
    img = pre ? pre : (!vk ? NULL : samples_ > 1 ? rn_vk_image_create_ms(vk, f, (uint32_t)desc.width, (uint32_t)desc.height, (uint32_t)samples_) : rn_vk_image_create_mips(vk, f, (uint32_t)desc.width, (uint32_t)rows, (uint32_t)slices, is2da, (uint32_t)askLevels));
    if (img) levels_ = rn_vk_image_levels(img);
    if (desc.mipmapLevelCount > levels_) { static unsigned said; if (said++ < 8) rn_log("texture %lux%lu type %ld: %lu mipmap levels asked, %lu made", (unsigned long)desc.width, (unsigned long)desc.height, (long)desc.textureType, (unsigned long)desc.mipmapLevelCount, (unsigned long)levels_); }
    if (!img) { rn_log("texture %lux%lu pixel format %lu: not supported (%s)", (unsigned long)desc.width, (unsigned long)desc.height, (unsigned long)desc.pixelFormat, f ? (vk ? rn_vk_image_last_error() : "RADV is not available") : "no Vulkan format for it"); return nil; }
    dev = d; pf = desc.pixelFormat; w = desc.width; h = rows; self->d = slices; usage_ = desc.usage; texel = rn_vk_format_texel_bytes(f);
    site_ = rn_site_enter('T');
    counted_ = YES; atomic_fetch_add(&g_tex_live, 1); atomic_fetch_add(&g_tex_made, 1); atomic_fetch_add(&g_tex_bytes, (unsigned long)w * h * self->d * texel);
    // The descriptor's swizzle applies when the texture is sampled (RenderBox's RG8Unorm glyph masks carry one); render targets and storage writes see the texels as stored.
    const MTLTextureSwizzleChannels ds = desc.swizzle;
    if (ds.red != MTLTextureSwizzleRed || ds.green != MTLTextureSwizzleGreen || ds.blue != MTLTextureSwizzleBlue || ds.alpha != MTLTextureSwizzleAlpha) {
        static const unsigned map[6] = {1, 2, 3, 4, 5, 6};               // VkComponentSwizzle: ZERO ONE R G B A for Zero One Red Green Blue Alpha
        const MTLTextureSwizzle in[4] = {ds.red, ds.green, ds.blue, ds.alpha};
        unsigned comp[4];
        for (int i = 0; i < 4; i++) comp[i] = in[i] < 6 ? map[in[i]] : 0;
        const int ok = rn_vk_image_set_swizzle(vk, img, comp);
        if (ok) swz = ds;
        static unsigned said;
        if (said++ < 16) rn_log("texture %lux%lu pixel format %lu with descriptor swizzle %u%u%u%u: %s", (unsigned long)w, (unsigned long)h, (unsigned long)pf, (unsigned)ds.red, (unsigned)ds.green, (unsigned)ds.blue, (unsigned)ds.alpha, ok ? "applied to sampling" : "not applied (view failed or A8)");
    }
    return self;
}
- (instancetype)initWithDevice:(id<MTLDevice>)device descriptor:(MTLTextureDescriptor *)desc {
    return [self initWithDevice:device descriptor:desc prebuiltImage:NULL];
}
- (void)dealloc { rn_site_leave(site_); if (srcDealloc) srcDealloc(srcBase, srcLen); if (counted_) { atomic_fetch_sub(&g_tex_live, 1); atomic_fetch_sub(&g_tex_bytes, (unsigned long)w * h * self->d * texel); } if (img) { if ((shadow || hbuf) && cardValid && !parent && !displayScan && surf && zfmt_ && img != shadow) { rn_vc_park(surf, surfPlane, w, h, zfmt_, usage_, cardSeed, (size_t)w * h * texel, img); img = NULL; } else if (zeroCopy && !parent && !displayScan && surf && zbase_ && img != shadow) rn_zc_park(surf, surfPlane, w, h, zfmt_, zbase_, zbytes_, img); else rn_vk_image_destroy(rn_vk_shared(), img); } if (shadow) { if (!parent && !displayScan && surf && zbase_ && zfmt_) rn_zc_park(surf, surfPlane, w, h, zfmt_, zbase_, zbytes_, shadow); else rn_vk_image_destroy(rn_vk_shared(), shadow); } if (hbuf) { if (!parent && !displayScan && surf && hbase_ && hbytes_) rn_hb_park(surf, surfPlane, hbase_, hbytes_, hbuf); else { rn_vk_batch_sync(rn_vk_shared()); rn_vk_buffer_destroy(rn_vk_shared(), hbuf); } } if (dep) rn_vk_depth_destroy(rn_vk_shared(), dep); if (surf) CFRelease(surf); }
// IOSurface-backed textures: check zero-copy / parked VRAM caches BEFORE allocating a new Vulkan image so recurring 4K video/IOSurface frames never allocate-and-discard 16 MB BOs.
- (instancetype)initWithDevice:(id<MTLDevice>)d descriptor:(MTLTextureDescriptor *)desc iosurface:(IOSurfaceRef)io plane:(NSUInteger)plane {
    if (!io) { rn_log("texture from an IOSurface: no surface"); return nil; }
    const size_t planes = IOSurfaceGetPlaneCount(io);
    if (plane >= (planes ? planes : 1)) { rn_log("texture from an IOSurface: plane %lu of a surface with %zu", (unsigned long)plane, planes); return nil; }
    const size_t sw = planes ? IOSurfaceGetWidthOfPlane(io, plane) : IOSurfaceGetWidth(io), sh = planes ? IOSurfaceGetHeightOfPlane(io, plane) : IOSurfaceGetHeight(io);
    const size_t sb = planes ? IOSurfaceGetBytesPerElementOfPlane(io, plane) : IOSurfaceGetBytesPerElement(io);
    const int zf = rn_vk_format_of(desc.pixelFormat);
    const unsigned ztexel = zf ? rn_vk_format_texel_bytes(zf) : 0;
    const size_t pl = planes ? plane : 0;
    BOOL isDispScan = NO;
    if (!planes) { CFTypeRef nm = IOSurfaceCopyValue(io, CFSTR("IOSurfaceName")); isDispScan = nm && CFGetTypeID(nm) == CFStringGetTypeID() && CFStringCompare((CFStringRef)nm, CFSTR("CoreDisplay Scanout"), 0) == kCFCompareEqualTo; if (nm) CFRelease(nm); }
    rn_vk *zvk = zf ? rn_vk_shared() : NULL;
    rn_vk_image *preImg = NULL, *preShadow = NULL;
    rn_vk_buffer *preHbuf = NULL;
    void *preHbase = NULL; size_t preHbytes = 0, preHpitch = 0, preHoff = 0;
    uint8_t *preZbase = NULL; size_t preZbytes = 0;
    uint32_t preCardSeed = 0; BOOL preCardValid = NO, preZeroCopy = NO;
    static int noZeroCopy = -1;
    if (noZeroCopy < 0) noZeroCopy = (getenv("RN_METAL_NO_ZEROCOPY") != NULL || access("/Users/Shared/rednavi-nozerocopy", F_OK) == 0) ? 1 : 0;
    const MTLTextureSwizzleChannels dsSwz = desc.swizzle;
    const BOOL idSwz = (dsSwz.red == MTLTextureSwizzleRed && dsSwz.green == MTLTextureSwizzleGreen && dsSwz.blue == MTLTextureSwizzleBlue && dsSwz.alpha == MTLTextureSwizzleAlpha);
    if (!noZeroCopy && idSwz && desc.textureType == MTLTextureType2D && desc.mipmapLevelCount <= 1 && desc.width == sw && desc.height == sh && ztexel == sb && zvk && zf) {
        uint8_t *sbase = IOSurfaceGetBaseAddress(io), *zbase = planes ? IOSurfaceGetBaseAddressOfPlane(io, plane) : sbase;
        const size_t zpitch = planes ? IOSurfaceGetBytesPerRowOfPlane(io, plane) : IOSurfaceGetBytesPerRow(io);
        const size_t zbytes = zbase && sbase && zbase >= sbase ? IOSurfaceGetAllocSize(io) - (size_t)(zbase - sbase) : 0;
        rn_vk_image *z = zbase && zbytes && !((uintptr_t)zbase & 4095) ? rn_zc_take(io, pl, sw, sh, zf, zbase) : NULL;
        if (!z && zbase && zbytes && !((uintptr_t)zbase & 4095)) z = rn_vk_image_from_host(zvk, zf, (uint32_t)sw, (uint32_t)sh, zbase, zpitch, zbytes);
        if (planes && !z) { static unsigned psaid; if (psaid++ < 6) rn_log("iosurface %u plane %lu %lux%lu: copies (start %s, %s)", (unsigned)IOSurfaceGetID(io), (unsigned long)plane, (unsigned long)sw, (unsigned long)sh, ((uintptr_t)zbase & 4095) ? "not page aligned" : "aligned", rn_vk_image_last_error()); }
        static unsigned said;
        if (z && !isDispScan && rn_zc_gpucopy_for(sw, sh)) {
            preShadow = z; preZbase = zbase; preZbytes = zbytes;
            uint32_t vs = 0; rn_vk_image *vi = rn_vc_take(io, pl, sw, sh, zf, desc.usage, &vs);
            if (vi) { preImg = vi; preCardSeed = vs; preCardValid = YES; }
            if (said++ < 6) rn_log("iosurface %u %lux%lu: copies on the card", (unsigned)IOSurfaceGetID(io), (unsigned long)sw, (unsigned long)sh);
        } else if (!z && !isDispScan && (rn_zc_gpucopy_for(sw, sh) || planes || (rn_is_ws() && sw * sh >= 16384)) && zbase && zbytes && !(zpitch % ztexel)) {
            void *hbBase = (void *)((uintptr_t)zbase & ~(uintptr_t)4095);
            const size_t planeSpan = (planes && zpitch * sh > 0 && zpitch * sh <= zbytes) ? (zpitch * sh) : zbytes;
            const size_t hbBytes = planeSpan + ((uintptr_t)zbase & 4095);
            rn_vk_buffer *hb = rn_hb_take(io, pl, hbBase, hbBytes);
            if (!hb) hb = rn_vk_buffer_from_host(zvk, hbBase, hbBytes);
            if (hb) {
                preHbuf = hb; preHbase = hbBase; preHbytes = hbBytes; preHpitch = zpitch; preHoff = (uintptr_t)zbase & 4095;
                uint32_t vs = 0; rn_vk_image *vi = rn_vc_take(io, pl, sw, sh, zf, desc.usage, &vs);
                if (vi) { preImg = vi; preCardSeed = vs; preCardValid = YES; }
                static unsigned hsaid; if (sw >= 128 && hsaid++ < 10) rn_log("iosurface %u %lux%lu: copies on the card (pitch %zu, buffer over the pages)", (unsigned)IOSurfaceGetID(io), (unsigned long)sw, (unsigned long)sh, zpitch);
            }
        } else if (z) {
            preImg = z; preZbase = zbase; preZbytes = zbytes; preZeroCopy = YES;
            if (said++ < 6) rn_log("iosurface %u %lux%lu: zero copy", (unsigned)IOSurfaceGetID(io), (unsigned long)sw, (unsigned long)sh);
        } else if (sw >= 128 && said++ < 30) rn_log("iosurface %u %lux%lu: copies (%s)", (unsigned)IOSurfaceGetID(io), (unsigned long)sw, (unsigned long)sh, rn_vk_image_last_error());
    }
    // A texel may hold several of the surface's elements side by side: VideoToolbox on macOS 15 writes a BGRA surface through an RGBA32Uint texture of a quarter of its width.
    const size_t srow = planes ? IOSurfaceGetBytesPerRowOfPlane(io, plane) : IOSurfaceGetBytesPerRow(io);
    if ((self = [self initWithDevice:d descriptor:desc prebuiltImage:preImg])) {
        const bool grouped = sb && texel > sb && texel % sb == 0 && w * texel <= srow;
        if (h > sh || !(texel == sb ? w <= sw : grouped)) {
            if (preShadow) rn_vk_image_destroy(zvk, preShadow);
            if (preHbuf) { rn_vk_batch_sync(zvk); rn_vk_buffer_destroy(zvk, preHbuf); }
            rn_log("texture from an IOSurface: plane %lu is %zux%zu with %zu bytes per element, the texture %lux%lu with %u", (unsigned long)plane, sw, sh, sb, (unsigned long)w, (unsigned long)h, texel);
            return nil;
        }
        surfPlane = pl;
        surf = (IOSurfaceRef)CFRetain(io);
        displayScan = isDispScan;
        if (preShadow) { shadow = preShadow; zfmt_ = zf; zbase_ = preZbase; zbytes_ = preZbytes; }
        if (preHbuf) { hbuf = preHbuf; hbase_ = preHbase; hbytes_ = preHbytes; zfmt_ = zf; hpitch = preHpitch; hoff = preHoff; }
        if (preZeroCopy) { zeroCopy = YES; zfmt_ = zf; zbase_ = preZbase; zbytes_ = preZbytes; }
        if (preCardValid) { cardSeed = preCardSeed; cardValid = YES; }
        if (!zeroCopy && !shadow && !hbuf && !displayScan) [self syncFromSurface];
    } else {
        if (preImg) rn_vk_image_destroy(zvk, preImg);
        if (preShadow) rn_vk_image_destroy(zvk, preShadow);
        if (preHbuf) { rn_vk_batch_sync(zvk); rn_vk_buffer_destroy(zvk, preHbuf); }
    }
    return self;
}
// The host copy is written under the batch lock, like replaceRegion and syncFromBuffer: a batch that records the upload of this image on another thread must not read the rows half written (torn
// rows) or clear the dirty flag after the new rows are in but before the flag is set (a lost update that leaves the old picture). The lock comes before the IOSurface lock, as everywhere.
- (void)syncFromSurface {
    if (!surf || zeroCopy || shadow || hbuf || displayScan) return;
    rn_vk_host_lock();
    [self syncFromSurfaceLocked];
    rn_vk_host_unlock();
}
- (void)syncFromSurfaceLocked {
    if (!surf || zeroCopy || shadow || hbuf || displayScan) return;
    // The seed only changes for writes made under IOSurfaceLock; surfaces are also written by other means (WindowServer's own compositor, the GPU of other processes), so every use copies
    // the surface again. A seed shortcut for small surfaces left stale titlebars and small rectangles in the picture.
    { const IOReturn lr = IOSurfaceLock(surf, kIOSurfaceLockReadOnly, NULL);
      if (lr != kIOReturnSuccess) { static unsigned said; if (said++ < 40) rn_log("iosurface %u plane %lu: lock failed (0x%x), the texture keeps its old pixels", (unsigned)IOSurfaceGetID(surf), (unsigned long)surfPlane, (unsigned)lr); return; } }
    const bool planar = IOSurfaceGetPlaneCount(surf) > 0;
    const uint8_t *src = planar ? IOSurfaceGetBaseAddressOfPlane(surf, surfPlane) : IOSurfaceGetBaseAddress(surf);
    const size_t pitch = planar ? IOSurfaceGetBytesPerRowOfPlane(surf, surfPlane) : IOSurfaceGetBytesPerRow(surf);
    int fresh = 0;
    uint8_t *dst = rn_vk_image_staging_overwrite(img, &fresh);
    if (!dst) { IOSurfaceUnlock(surf, kIOSurfaceLockReadOnly, NULL); return; }
    {   // Experiment switch /Users/Shared/rednavi-yuvgrey: the planes of a planar surface are mid grey (luma and neutral chroma) instead of the surface's contents
        static int grey = -1;
        if (grey < 0) grey = access("/Users/Shared/rednavi-yuvgrey", F_OK) == 0;
        if (grey && planar) {
            IOSurfaceUnlock(surf, kIOSurfaceLockReadOnly, NULL);
            if (dst[0] != 0x80) { memset(dst, 0x80, w * h * texel); rn_vk_image_host_wrote(img); }
            return;
        }
    }
    if (!planar && texel == 4 && w >= 256) rn_srcdump(surf, src, pitch, w, h);      // experiment: the surface's own bytes, to compare with what the card holds (only while a pass capture runs)
    {   // diagnostic: which surfaces are copied on the CPU at every use (the copy is what WindowServer spends its CPU on); logged at the 1st and every 300th use of each
        static NSMutableDictionary<NSNumber *, NSNumber *> *uses; if (!uses) uses = [NSMutableDictionary new];
        NSNumber *key = @((uint64_t)IOSurfaceGetID(surf) * 8 + surfPlane); const unsigned n = uses[key].unsignedIntValue + 1; uses[key] = @(n);
        if ((n == 1 || n % 300 == 0) && uses.count < 400) rn_log("cpu copy of iosurface %u plane %lu (%lux%lu, %u bytes per texel, %zu planes, plane start %s): use %u", (unsigned)IOSurfaceGetID(surf), (unsigned long)surfPlane, (unsigned long)w, (unsigned long)h, texel, IOSurfaceGetPlaneCount(surf), ((uintptr_t)src & 4095) ? "not page aligned" : "aligned", n);
    }
    BOOL changed = fresh != 0;      // rows that are the same are not written, and an image that did not change is not uploaded to the card again
    for (NSUInteger y = 0; y < h; y++) {
        uint8_t *d = dst + y * w * texel; const uint8_t *r = src + y * pitch;
        if (!changed && !rn_differs(d, r, w * texel)) continue;
        changed = YES;
        if (pitch == w * texel) { memcpy(d, r, (h - y) * w * texel); break; }      // packed rows: everything from the first difference on is one copy
        memcpy(d, r, w * texel);
    }
    IOSurfaceUnlock(surf, kIOSurfaceLockReadOnly, NULL);
    surfSeed = IOSurfaceGetSeed(surf);
    if (changed) rn_vk_image_host_wrote(img);
    if ((w == 161 || w == 249) && w == h && texel == 4) {   // the window shadow textures: when their bytes change, and the seed (who writes them is not known; a hash that never changes after the first use means the
        static uint64_t seen[8]; static uint32_t seenId[8]; static unsigned nseen;   // notch in their outline was there from the start)
        uint64_t hsh = 1469598103934665603ull; for (size_t i = 0; i < (size_t)w * h * texel; i++) hsh = (hsh ^ dst[i]) * 1099511628211ull;
        const uint32_t sid = (uint32_t)IOSurfaceGetID(surf); unsigned k = 0; while (k < nseen && seenId[k] != sid) k++;
        if (k == nseen && nseen < 8) { seenId[nseen] = sid; seen[nseen++] = 0; }
        if (k < 8 && seen[k] != hsh) { rn_log("shadow texture surface %u %lux%lu: bytes %016llx (were %016llx), seed %u, rows %s", sid, (unsigned long)w, (unsigned long)h, (unsigned long long)hsh, (unsigned long long)seen[k], (unsigned)surfSeed, changed ? "rewritten" : "same as the host copy"); seen[k] = hsh; }
    }
}
- (void)syncToSurface {
    if (!surf || zeroCopy) return;
    const uint8_t *src = rn_vk_image_staging(img);      // before the IOSurface lock: it can take the batch lock, and syncFromSurface takes the batch lock first
    if (!src) return;
    if (IOSurfaceLock(surf, 0, NULL) != kIOReturnSuccess) return;
    const bool planar = IOSurfaceGetPlaneCount(surf) > 0;
    uint8_t *dst = planar ? IOSurfaceGetBaseAddressOfPlane(surf, surfPlane) : IOSurfaceGetBaseAddress(surf);
    const size_t pitch = planar ? IOSurfaceGetBytesPerRowOfPlane(surf, surfPlane) : IOSurfaceGetBytesPerRow(surf);
    for (NSUInteger y = 0; y < h; y++) memcpy(dst + y * pitch, src + y * w * texel, w * texel);
    {   // measurement: how much of what the GPU wrote is not black (4096 sampled texels of a 4-byte format), for the first writes and then every 400th
        static unsigned n; unsigned k = n++;
        if (texel == 4 && w >= 256 && (k < 24 || k % 400 == 0)) {
            unsigned nz = 0; uint32_t v0 = 0;
            for (unsigned i = 0; i < 4096; i++) { size_t yy = ((size_t)i * 2654435761u) % h, xx = ((size_t)i * 40503u) % w; uint32_t px = *(const uint32_t *)(src + (yy * w + xx) * 4); if (px & 0x00ffffff) nz++; if (i == 0) v0 = px; }
            rn_log("syncToSurface #%u: surface %u %lux%lu, %u of 4096 sampled texels not black (first %08x)", k, (unsigned)IOSurfaceGetID(surf), (unsigned long)w, (unsigned long)h, nz, v0);
        }
    }
    IOSurfaceUnlock(surf, 0, NULL);
    surfSeed = IOSurfaceGetSeed(surf);
}
// A texture over one of our buffers shares the buffer's bytes in Metal: what a kernel writes into the buffer is what the texture reads, and the other way round. Here the texture is an
// image with a host copy of its own, so the rows are copied from the buffer's memory (staged through host memory when the buffer is in VRAM) before each dispatch that uses the texture,
// and back into the buffer after a dispatch that wrote it (rn_imageToBuffer). Geekbench's RAW workload blurs with MPS between two of its kernels over textures made inside its
// buffers; with the rows copied only when the command buffer was committed the blur read the buffer from before the kernels ran and its result never reached the buffer.
// inBatch: called inside an open batch (rn_vk_batch_begin), whose recorded work has to run before a copy on the card made now.
static const uint8_t *rn_buf_bytes_for_host(rn_vk *vk, RedNaviMTLBuffer *bf, NSUInteger off, size_t span, BOOL inBatch, rn_vk_buffer **stage) {
    *stage = NULL;
    uint8_t *c = rn_vk_buffer_contents(bf->b);
    if (c && !rn_vk_buffer_slow_read(bf->b, span)) return c + off;
    if (!(*stage = rn_vk_buffer_create(vk, span))) return NULL;
    if (bf->managedDev_) [RedNaviMTLBuffer rn_flushDirty:bf];
    if (inBatch) rn_vk_batch_sync(vk);                  // nothing recorded after this: the copy below is submitted and waited for by itself, with the lock held
    const int rc = rn_vk_buffer_copy(vk, bf->b, off, *stage, 0, span);
    if (rc) { rn_vk_buffer_destroy(vk, *stage); *stage = NULL; return NULL; }
    return rn_vk_buffer_contents(*stage);
}
- (void)rn_bufferToImage:(BOOL)inBatch {
    rn_vk *vk = rn_vk_shared();
    if (!srcBuf || !img || !vk || !w || !h) return;
    if (!rn_vk_image_buffer_copy(vk, img, srcBuf->b, srcOff, srcBpr, 1)) return;     // on the card, in the open batch
    if (inBatch) rn_vk_batch_sync(vk);                                                // the host path reads the buffer: recorded work runs first
    const size_t row = w * texel, span = srcBpr * (h - 1) + row;
    rn_vk_buffer *stage;
    const uint8_t *src = rn_buf_bytes_for_host(vk, srcBuf, srcOff, span, inBatch, &stage);
    if (!src) { static int said; if (said++ < 20) rn_log("texture over a buffer: the buffer's rows cannot be read"); return; }
    rn_vk_host_lock();
    uint8_t *dst = rn_vk_image_staging(img); const size_t pitch = rn_vk_image_row_bytes(img);
    BOOL changed = NO;
    for (NSUInteger y = 0; y < h; y++) if (memcmp(dst + y * pitch, src + y * srcBpr, row)) { memcpy(dst + y * pitch, src + y * srcBpr, row); changed = YES; }
    if (changed) rn_vk_image_host_wrote(img);
    rn_vk_host_unlock();
    if (stage) rn_vk_buffer_destroy(vk, stage);
}
- (void)rn_imageToBuffer:(BOOL)inBatch {
    rn_vk *vk = rn_vk_shared();
    if (!srcBuf || !img || !vk || !w || !h) return;
    if (!rn_vk_image_buffer_copy(vk, img, srcBuf->b, srcOff, srcBpr, 0)) return;
    if (inBatch) rn_vk_batch_sync(vk);
    const size_t row = w * texel, span = srcBpr * (h - 1) + row;
    const uint8_t *src = rn_vk_image_staging(img); const size_t pitch = rn_vk_image_row_bytes(img);
    uint8_t *c = rn_vk_buffer_contents(srcBuf->b);
    if (c) { for (NSUInteger y = 0; y < h; y++) memcpy(c + srcOff + y * srcBpr, src + y * pitch, row); }
    else {
        rn_vk_buffer *stage = NULL;
        uint8_t *dst = srcBpr == row ? ((stage = rn_vk_buffer_create(vk, span)) ? rn_vk_buffer_contents(stage) : NULL) : (uint8_t *)rn_buf_bytes_for_host(vk, srcBuf, srcOff, span, inBatch, &stage);   // rows with gaps: the gaps are kept
        if (!dst || !stage) { if (stage) rn_vk_buffer_destroy(vk, stage); static int said; if (said++ < 20) rn_log("texture over a buffer: the rows cannot be written back to the buffer"); return; }
        for (NSUInteger y = 0; y < h; y++) memcpy(dst + y * srcBpr, src + y * pitch, row);
        if (srcBuf->managedDev_) [RedNaviMTLBuffer rn_flushDirty:srcBuf];
        if (inBatch) rn_vk_batch_sync(vk);
        const int rc = rn_vk_buffer_copy(vk, stage, 0, srcBuf->b, srcOff, span);
        rn_vk_buffer_destroy(vk, stage);
        if (rc) { static int said; if (said++ < 20) rn_log("texture over a buffer: copying the rows into the buffer on the card failed"); return; }
    }
}
- (void)syncFromBuffer {
    if (!srcBuf && !srcRaw) return;
    if (srcBuf) { [self rn_bufferToImage:NO]; return; }
    rn_vk_host_lock();
    const uint8_t *src = srcBuf ? (const uint8_t *)[(id<MTLBuffer>)srcBuf contents] + srcOff : srcRaw;
    int fresh = 0;
    uint8_t *dst = rn_vk_image_staging_overwrite(img, &fresh);
    // Only what differs is written, and an image that did not change is not uploaded to the card again. The caller's memory is read through the kernel copy (it can vanish under us), a row at a time.
    BOOL changed = fresh != 0;
    // One kernel call for the whole image when it fits the scratch (the row loop below cost one mach message per row: Launchpad's folder animation spent most of a frame in vm_read_overwrite, 2026-11-21).
    // The scratch is shared and only used under the host lock taken above.
    static uint8_t *scratch; static size_t scratchCap;
    const size_t span = srcBpr * (h - 1) + w * texel;
    if (h > 1 && span <= (64u << 20)) {
        // Fast path for WindowServer backing stores: one mach_vm_region check for the full span, then diff/copy straight from src without a second full-image copy through scratch.
        if (rn_direct_copy_ok(src, span)) {
            if (srcBpr == w * texel) {
                if (fresh || rn_differs(dst, src, span)) { memcpy(dst, src, span); changed = YES; }
            } else {
                for (NSUInteger y = 0; y < h; y++) {
                    const uint8_t *s = src + y * srcBpr;
                    uint8_t *row = dst + y * w * texel;
                    if (fresh || rn_differs(row, s, w * texel)) { memcpy(row, s, w * texel); changed = YES; }
                }
            }
            if (changed) rn_vk_image_host_wrote(img);
            rn_vk_host_unlock();
            if (changed) [self rn_clientMips];
            return;
        }
        if (span > scratchCap) { free(scratch); scratchCap = span; scratch = malloc(scratchCap); }
        if (scratch && rn_copy_from_caller(scratch, src, span)) {
            for (NSUInteger y = 0; y < h; y++) {
                const uint8_t *s = scratch + y * srcBpr;
                uint8_t *d = dst + y * w * texel;
                if (fresh || rn_differs(d, s, w * texel)) { memcpy(d, s, w * texel); changed = YES; }
            }
            if (changed) rn_vk_image_host_wrote(img);
            rn_vk_host_unlock();
            if (changed) [self rn_clientMips];
            return;
        }
        // not readable as a whole (the last row may end the mapping, or it vanished): the row loop below skips what cannot be read
    }
    if (fresh && dst) memset(dst, 0, (size_t)w * h * texel);
    uint8_t rowbuf[16384];
    const BOOL small = w * texel <= sizeof(rowbuf);
    for (NSUInteger y = 0; y < h; y++) {
        uint8_t *d = dst + y * w * texel;
        BOOL ok;
        if (small && !changed) {
            ok = rn_copy_from_caller(rowbuf, src + y * srcBpr, w * texel);
            if (ok && rn_differs(d, rowbuf, w * texel)) { memcpy(d, rowbuf, w * texel); changed = YES; }
        } else {
            ok = rn_copy_from_caller(d, src + y * srcBpr, w * texel);
            if (ok) changed = YES;
        }
        if (!ok) {
            static unsigned said;
            if (said++ < 20) {      // what the memory is: its region (start, size, protection, user tag) or that no region holds it
                mach_vm_address_t ra = (mach_vm_address_t)(uintptr_t)(src + y * srcBpr); mach_vm_size_t rs = 0; natural_t depth = 99;
                vm_region_submap_info_data_64_t ri; mach_msg_type_number_t rc = VM_REGION_SUBMAP_INFO_COUNT_64;
                const kern_return_t kr = mach_vm_region_recurse(mach_task_self(), &ra, &rs, &depth, (vm_region_recurse_info_t)&ri, &rc);
                rn_log("texture over caller memory %p (%lux%lu, %lu bytes per row): row %lu cannot be read, skipped; region kr %d at 0x%llx size 0x%llx prot %d/%d tag %u share %u",
                       (const void *)src, (unsigned long)w, (unsigned long)h, (unsigned long)srcBpr, (unsigned long)y, kr, (unsigned long long)ra, (unsigned long long)rs, kr ? -1 : ri.protection, kr ? -1 : ri.max_protection, kr ? 0 : ri.user_tag, kr ? 0 : ri.share_mode);
            }
            break;
        }
    }
    if (changed) rn_vk_image_host_wrote(img);
    rn_vk_host_unlock();
    if (changed) [self rn_clientMips];
}
// Client memory holds level 0 only (QuartzCore's newTiledTextureWithBytesNoCopy: the lock screen's account picture is 144 x 144 with a full mip chain, drawn at 40 x 40 through a sampler
// with linear mipmaps). The other levels are made from it on the card each time level 0 changes; left empty they sampled as transparent and the picture did not show (2026-12-06).
- (void)rn_clientMips {
    if (levels_ > 1 && srcRaw && img) rn_vk_image_gen_mips(rn_vk_shared(), img);
}
- (id<MTLDevice>)device { return dev; }
- (NSString *)label { return label_; }
- (void)setLabel:(NSString *)l { label_ = [l copy]; }
- (MTLResourceOptions)resourceOptions { return 0; }
- (MTLStorageMode)storageMode { return MTLStorageModeShared; }
- (MTLCPUCacheMode)cpuCacheMode { return MTLCPUCacheModeDefaultCache; }
- (MTLHazardTrackingMode)hazardTrackingMode { return MTLHazardTrackingModeUntracked; }
- (NSUInteger)allocatedSize { return w * h * d * texel; }
- (id<MTLHeap>)heap { return nil; }
- (NSUInteger)heapOffset { return 0; }
- (BOOL)isAliasable { return NO; }
- (void)makeAliasable {}
- (MTLPurgeableState)setPurgeableState:(MTLPurgeableState)state { return MTLPurgeableStateNonVolatile; }
- (id<MTLResource>)rootResource { return nil; }
- (id<MTLTexture>)parentTexture { return (id)parent; }
- (NSUInteger)parentRelativeLevel { return 0; }
- (NSUInteger)parentRelativeSlice { return 0; }
- (id<MTLBuffer>)buffer { return (id)srcBuf; }
- (NSUInteger)bufferOffset { return srcOff; }
- (NSUInteger)bufferBytesPerRow { return srcBpr; }
- (IOSurfaceRef)iosurface { return surf; }
- (NSUInteger)iosurfacePlane { return surfPlane; }
// Texture views: another pixel format of the same texel size and/or swizzled components over the same storage. Only the whole of a 2D, one-level texture can be viewed.
- (RedNaviMTLTexture *)viewWithPixelFormat:(MTLPixelFormat)newPf swizzle:(const MTLTextureSwizzleChannels *)sw { return [self viewWithPixelFormat:newPf swizzle:sw levels:NSMakeRange(0, levels_ ? levels_ : 1)]; }
// A view of some of the levels (a level of a blur chain as a render target): its size is that of its first level, its level l is the texture's level lv.location + l.
- (RedNaviMTLTexture *)viewWithPixelFormat:(MTLPixelFormat)newPf swizzle:(const MTLTextureSwizzleChannels *)sw levels:(NSRange)lv {
    const NSUInteger n = RN_LAYERED(ttype) ? (d ? d : 1) : 1;
    return [self viewWithPixelFormat:newPf swizzle:sw levels:lv slices:NSMakeRange(0, n) asType:ttype];
}
- (RedNaviMTLTexture *)viewWithPixelFormat:(MTLPixelFormat)newPf swizzle:(const MTLTextureSwizzleChannels *)sw levels:(NSRange)lv slices:(NSRange)sl asType:(MTLTextureType)type {
    if (!img && dep) return self;
    const int dfv = rn_depth_format_of(newPf);
    const int f = dfv ? (dfv == RN_VK_D16 ? RN_VK_R16 : RN_VK_R32F) : rn_vk_format_of(newPf);
    rn_vk *vk = f ? rn_vk_shared() : NULL;
    if (!vk) { rn_log("texture view: pixel format %lu is not supported", (unsigned long)newPf); return nil; }
    unsigned comp[4], *cp = NULL;
    if (sw) {
        const MTLTextureSwizzle in[4] = {sw->red, sw->green, sw->blue, sw->alpha};
        static const unsigned map[6] = {1, 2, 3, 4, 5, 6};               // VkComponentSwizzle: ZERO ONE R G B A for Zero One Red Green Blue Alpha
        for (int i = 0; i < 4; i++) comp[i] = in[i] < 6 ? map[in[i]] : 0;
        cp = comp;
    }
    const int as2d = (type == MTLTextureType2D && sl.length == 1) ? 1 : (type == MTLTextureType2DArray ? 2 : 0);
    rn_vk_image *v = rn_vk_image_view_slice(vk, img, f, cp, (uint32_t)lv.location, (uint32_t)lv.length, (uint32_t)sl.location, (uint32_t)sl.length, as2d);
    if (!v) { rn_log("texture view: pixel format %lu does not fit the texture (texel size), cannot be sampled, or levels %lu+%lu / slices %lu+%lu are outside it", (unsigned long)newPf, (unsigned long)lv.location, (unsigned long)lv.length, (unsigned long)sl.location, (unsigned long)sl.length); return nil; }
    RedNaviMTLTexture *t = [[RedNaviMTLTexture alloc] init];
    t->img = v; t->dev = dev; t->pf = newPf; t->w = rn_lvl(w, lv.location); t->h = rn_lvl(h, lv.location); t->d = RN_LAYERED(type) ? sl.length : (type == MTLTextureType3D ? rn_lvl(d, lv.location) : 1); t->ttype = type; t->alen = (type == MTLTextureType1DArray) ? sl.length : (type == MTLTextureType1D ? 1 : alen); t->texel = texel; t->usage_ = usage_;
    t->levels_ = lv.length; t->samples_ = samples_;
    t->parent = parent ? parent : self;
    t->zeroCopy = t->parent->zeroCopy;
    t->displayScan = t->parent->displayScan;
    t->surf = t->parent->surf ? (IOSurfaceRef)CFRetain(t->parent->surf) : NULL;
    t->swz = sw ? *sw : (MTLTextureSwizzleChannels){MTLTextureSwizzleRed, MTLTextureSwizzleGreen, MTLTextureSwizzleBlue, MTLTextureSwizzleAlpha};
    return t;
}
- (id<MTLTexture>)newTextureViewWithPixelFormat:(MTLPixelFormat)newPf { return (id)[self viewWithPixelFormat:newPf swizzle:NULL]; }
static BOOL rn_slice_view_ok(RedNaviMTLTexture *t, MTLTextureType type, NSRange levels, NSRange slices) {
    const MTLTextureType own = t.textureType;
    const NSUInteger n = own == MTLTextureType2DArray ? t.arrayLength : own == MTLTextureTypeCube ? 6 : own == MTLTextureTypeCubeArray ? 6 * t.arrayLength : own == MTLTextureType1DArray ? t.arrayLength : 1;
    if (levels.length && levels.location + levels.length <= t.mipmapLevelCount && slices.length && slices.location + slices.length <= n) {
        if (type == own || (type == MTLTextureType2D && slices.length == 1 && RN_LAYERED(own)) || (type == MTLTextureType2DArray && own == MTLTextureType2D && slices.length == 1)) return YES;
    }
    rn_log("texture view: unsupported view (type %ld of %ld, slices %lu+%lu of %lu, levels %lu+%lu of %lu)", (long)type, (long)own, (unsigned long)slices.location, (unsigned long)slices.length, (unsigned long)n, (unsigned long)levels.location, (unsigned long)levels.length, (unsigned long)t.mipmapLevelCount);
    return NO;
}
- (id<MTLTexture>)newTextureViewWithPixelFormat:(MTLPixelFormat)newPf textureType:(MTLTextureType)type levels:(NSRange)levels slices:(NSRange)slices {
    if (!rn_slice_view_ok(self, type, levels, slices)) return nil;
    return (id)[self viewWithPixelFormat:newPf swizzle:NULL levels:levels slices:slices asType:type];
}
- (id<MTLTexture>)newTextureViewWithPixelFormat:(MTLPixelFormat)newPf textureType:(MTLTextureType)type levels:(NSRange)levels slices:(NSRange)slices swizzle:(MTLTextureSwizzleChannels)swizzle {
    if (!rn_slice_view_ok(self, type, levels, slices)) return nil;
    return (id)[self viewWithPixelFormat:newPf swizzle:&swizzle levels:levels slices:slices asType:type];
}
- (MTLTextureSwizzleChannels)swizzle { return swz.red == swz.green && swz.green == swz.blue && swz.blue == swz.alpha && swz.red == 0 && !parent ? (MTLTextureSwizzleChannels){MTLTextureSwizzleRed, MTLTextureSwizzleGreen, MTLTextureSwizzleBlue, MTLTextureSwizzleAlpha} : swz; }
// Private: the swizzle packed one channel per byte, red in the low byte (identity 0x05040302). AppleMetalOpenGLRenderer compares it with the swizzle a GL texture wants before it
// makes a view; the generic answer 0 is no valid swizzle, and the renderer then gave up on the view ("unhandled ... diffSwizzleKey").
- (BOOL)isWriteComplete { RedNaviMTLTexture *r = parent ? parent : self; return atomic_load(&r->queued_) <= 0; }
- (BOOL)isComplete { return [self isWriteComplete]; }
- (void)waitUntilComplete { rn_tex_wait_idle(self); }
- (uint32_t)swizzleKey { const MTLTextureSwizzleChannels c = [self swizzle]; return (uint32_t)c.red | (uint32_t)c.green << 8 | (uint32_t)c.blue << 16 | (uint32_t)c.alpha << 24; }
- (MTLTextureCompressionType)compressionType { return MTLTextureCompressionTypeLossless; }
- (MTLResourceID)gpuResourceID { MTLResourceID r = {img ? rn_vk_bindless_image_slot(rn_vk_shared(), img) : 0}; return r; }
- (kern_return_t)setOwnerWithIdentity:(task_id_token_t)token { return 0; }
- (id<MTLTexture>)newRemoteTextureViewForDevice:(id<MTLDevice>)device { rn_log("newRemoteTextureViewForDevice: not supported"); return nil; }
- (MTLSharedTextureHandle *)newSharedTextureHandle { return rn_shared_texture_handle_of(self); }
- (id<MTLTexture>)remoteStorageTexture { return nil; }
- (MTLTextureType)textureType { return (alen && (ttype == MTLTextureType1D || ttype == MTLTextureType1DArray)) || RN_LAYERED(ttype) || ttype == MTLTextureType2DMultisample ? ttype : (d > 1 ? MTLTextureType3D : MTLTextureType2D); }
- (MTLPixelFormat)pixelFormat { return pf; }
- (NSUInteger)width { return w; }
- (NSUInteger)height { return (alen && (ttype == MTLTextureType1D || ttype == MTLTextureType1DArray)) ? 1 : h; }
- (NSUInteger)depth { return RN_LAYERED(ttype) ? 1 : d; }
- (NSUInteger)mipmapLevelCount { return levels_ ? levels_ : 1; }
- (NSUInteger)sampleCount { return samples_ ? samples_ : 1; }
- (NSUInteger)arrayLength { return ttype == MTLTextureType2DArray || ttype == MTLTextureType1DArray ? d : 1; }
- (MTLTextureUsage)usage { return usage_; }
- (BOOL)isShareable { return NO; }
- (BOOL)isFramebufferOnly { return NO; }
- (BOOL)allowGPUOptimizedContents { return NO; }
- (BOOL)isSparse { return NO; }
- (NSUInteger)firstMipmapInTail { return 0; }
- (NSUInteger)tailSizeInBytes { return 0; }
- (BOOL)clampRegion:(MTLRegion)r level:(NSUInteger)l {
    return l < (levels_ ? levels_ : 1) && r.origin.x + r.size.width <= rn_lvl(w, l) && r.origin.y + r.size.height <= rn_lvl(h, l) && r.origin.z + r.size.depth <= rn_lvl_depth(self, l);
}
- (void)replaceRegion:(MTLRegion)region mipmapLevel:(NSUInteger)level slice:(NSUInteger)slice withBytes:(const void *)bytes bytesPerRow:(NSUInteger)bpr bytesPerImage:(NSUInteger)bpi {
    if (!img) {   // a depth or stencil texture (rn_vk_depth: no host copy; ANGLE fills WebGL's depth buffer this way) or one with no image: nothing to write into
        static atomic_int said; if (atomic_fetch_add(&said, 1) < 4) rn_log("replaceRegion: texture with no host image ignored (pixel format %lu, %lux%lu, depth %d)", (unsigned long)pf, (unsigned long)w, (unsigned long)h, dep != NULL);
        return;
    }
    if (RN_LAYERED(ttype) && slice && !region.origin.z && region.size.depth == 1) { region.origin.z = slice; slice = 0; }   // a slice of a 2D array is stored like a depth slice
    if (slice || ![self clampRegion:region level:level]) { rn_log("replaceRegion: level %lu slice %lu or region outside the texture ignored (type %ld, %lux%lux%lu, array %lu)", (unsigned long)level, (unsigned long)slice, (long)ttype, (unsigned long)w, (unsigned long)h, (unsigned long)d, (unsigned long)alen); return; }
    rn_tex_wait_idle(self);
    // a texture made inside a buffer, written in part: the whole image goes back into the buffer below, so the host copy gets the buffer's rows first
    { RedNaviMTLTexture *root = parent ? parent : self;
      if (root->srcBuf && !level && (region.origin.x || region.origin.y || region.origin.z || region.size.width < w || region.size.height < h)) [root rn_bufferToImage:NO]; }
    rn_vk_host_lock();
    size_t pitch;                                         // a zero-copy IOSurface image has the surface's row pitch
    uint8_t *dst = rn_level_host(self, img, level, &pitch);
    const NSUInteger lh = rn_lvl(h, level);
    if (!bpi) bpi = bpr * region.size.height;
    for (NSUInteger z = 0; z < region.size.depth; z++)
        for (NSUInteger y = 0; y < region.size.height; y++)
            memcpy(dst + ((region.origin.z + z) * lh + region.origin.y + y) * pitch + region.origin.x * texel, (const uint8_t *)bytes + z * bpi + y * bpr, region.size.width * texel);
    rn_vk_image_host_wrote(img);
    rn_vk_host_unlock();
    if ((w == 161 || w == 249) && w == h) rn_log("shadow texture %lux%lu: replaceRegion (%lu,%lu %lux%lu) from %p", (unsigned long)w, (unsigned long)h, (unsigned long)region.origin.x, (unsigned long)region.origin.y, (unsigned long)region.size.width, (unsigned long)region.size.height, __builtin_return_address(0));
    rn_display_host_write_note((__bridge void *)self, "replaceRegion");
    // a texture made inside a buffer: the buffer holds the texels (Geekbench 505 fills its sky texture this way), so the rows go into it too, or the next sync from the buffer would undo the write
    RedNaviMTLTexture *root = parent ? parent : self;
    if (root->srcBuf && !level) [root rn_imageToBuffer:NO];
    [self syncToSurface];
}
- (void)replaceRegion:(MTLRegion)region mipmapLevel:(NSUInteger)level withBytes:(const void *)bytes bytesPerRow:(NSUInteger)bpr {
    [self replaceRegion:region mipmapLevel:level slice:0 withBytes:bytes bytesPerRow:bpr bytesPerImage:0];
}
- (void)getBytes:(void *)out bytesPerRow:(NSUInteger)bpr bytesPerImage:(NSUInteger)bpi fromRegion:(MTLRegion)region mipmapLevel:(NSUInteger)level slice:(NSUInteger)slice {
    if (!img) {   // a depth or stencil texture: its contents are never read back (rn_vk_depth has no host copy); zeros
        static atomic_int said; if (atomic_fetch_add(&said, 1) < 4) rn_log("getBytes: texture with no host image read as zeros (pixel format %lu, %lux%lu, depth %d)", (unsigned long)pf, (unsigned long)w, (unsigned long)h, dep != NULL);
        if (!bpi) bpi = bpr * region.size.height;
        for (NSUInteger z = 0; z < region.size.depth; z++) for (NSUInteger y = 0; y < region.size.height; y++) memset((uint8_t *)out + z * bpi + y * bpr, 0, MIN(bpr, region.size.width * (texel ? texel : 4)));
        return;
    }
    if (RN_LAYERED(ttype) && slice && !region.origin.z && region.size.depth == 1) { region.origin.z = slice; slice = 0; }
    if (slice || ![self clampRegion:region level:level]) { rn_log("getBytes: level %lu slice %lu or region outside the texture ignored (type %ld, %lux%lux%lu, array %lu)", (unsigned long)level, (unsigned long)slice, (long)ttype, (unsigned long)w, (unsigned long)h, (unsigned long)d, (unsigned long)alen); return; }
    rn_tex_wait_idle(self);
    [self syncFromSurface];
    { RedNaviMTLTexture *root = parent ? parent : self; if (root->srcBuf && !level) [root rn_bufferToImage:NO]; }   // a texture made inside a buffer: the buffer holds the current texels
    rn_vk_image *card = level ? NULL : rn_display_vram_peek((__bridge void *)self);      // a scanout surface's pixels are in the card's copy, not in the texture's own image
    size_t pitch;
    const uint8_t *src = rn_level_host(self, card ? card : img, level, &pitch);
    const NSUInteger lh = rn_lvl(h, level);
    if (!bpi) bpi = bpr * region.size.height;
    for (NSUInteger z = 0; z < region.size.depth; z++)
        for (NSUInteger y = 0; y < region.size.height; y++)
            memcpy((uint8_t *)out + z * bpi + y * bpr, src + ((region.origin.z + z) * lh + region.origin.y + y) * pitch + region.origin.x * texel, region.size.width * texel);
}
- (void)getBytes:(void *)out bytesPerRow:(NSUInteger)bpr fromRegion:(MTLRegion)region mipmapLevel:(NSUInteger)level {
    [self getBytes:out bytesPerRow:bpr bytesPerImage:0 fromRegion:region mipmapLevel:level slice:0];
}
@end
#include "rn_mtl3_shared_texture.inc"

@interface RedNaviMTLSamplerState : NSObject {
@public
    rn_vk_sampler *s;
    id<MTLDevice> dev;
    NSString *label_;
}
@end
@implementation RedNaviMTLSamplerState
- (MTLResourceID)gpuResourceID { MTLResourceID r = {s ? rn_vk_bindless_sampler_slot(rn_vk_shared(), s) : 0}; return r; }
+ (void)load { class_addProtocol(self, @protocol(MTLSamplerState)); }
- (void)dealloc { if (s) rn_vk_sampler_destroy(rn_vk_shared(), s); }
- (id<MTLDevice>)device { return dev; }
- (NSString *)label { return label_; }
- (void)setLabel:(NSString *)l { label_ = [l copy]; }
@end

static uint32_t rn_address_of(MTLSamplerAddressMode m) {
    switch (m) {
    case MTLSamplerAddressModeClampToEdge: case MTLSamplerAddressModeMirrorClampToEdge: return 1;
    case MTLSamplerAddressModeRepeat: return 2;
    case MTLSamplerAddressModeMirrorRepeat: return 3;
    case MTLSamplerAddressModeClampToZero: return 0;
    default: return 4;
    }
}
static id rn_new_sampler_state(id<MTLDevice> dev, MTLSamplerDescriptor *d) {
    rn_vk *vk = rn_vk_shared();
    if (!vk) return nil;
    rn_vk_sampler_desc sd;
    memset(&sd, 0, sizeof(sd));
    sd.min_filter = d.minFilter == MTLSamplerMinMagFilterLinear;
    sd.mag_filter = d.magFilter == MTLSamplerMinMagFilterLinear;
    sd.mip_filter = d.mipFilter == MTLSamplerMipFilterLinear ? 2 : d.mipFilter == MTLSamplerMipFilterNearest ? 1 : 0;
    sd.address[0] = rn_address_of(d.sAddressMode); sd.address[1] = rn_address_of(d.tAddressMode); sd.address[2] = rn_address_of(d.rAddressMode);
    sd.pixel_coords = !d.normalizedCoordinates;
    sd.border = d.borderColor == MTLSamplerBorderColorOpaqueBlack ? 1 : d.borderColor == MTLSamplerBorderColorOpaqueWhite ? 2 : 0;
    sd.lod_min = d.lodMinClamp; sd.lod_max = d.lodMaxClamp;
    RedNaviMTLSamplerState *st = [RedNaviMTLSamplerState new];
    st->s = rn_vk_sampler_create(vk, &sd);
    st->dev = dev;
    if (!st->s) { rn_log("sampler state: RADV refused it"); return nil; }
    return st;
}

@interface RedNaviMTLComputePipelineState : NSObject {
@public
    rn_vk_compute *c;
    unsigned nbind;                  // resources of the pipeline, in the order of its rn_vk bindings
    unsigned metalIndex[RN_VK_MAX_BINDINGS];   // the Metal index each of them takes (buffer, texture or sampler index, by kind)
    unsigned kind[RN_VK_MAX_BINDINGS];         // RN_VK_BUFFER, RN_VK_SAMPLED_IMAGE, RN_VK_STORAGE_IMAGE, RN_VK_SAMPLER or RN_VK_STATIC_SAMPLER
    unsigned push;                   // bytes of push constants (the hand-made SPIR-V path; 0 for translated kernels)
    unsigned pushIndex;              // the Metal index that setBytes fills into the push constants (0xffffffff: none: setBytes data becomes a small buffer)
    BOOL spec;                       // the threadgroup size is specialized at dispatch (translated kernels)
    BOOL dyn;                        // translated kernel with the grid in push constants: run with rn_vk_dispatch_threads
    unsigned localSize[3];
    id<MTLDevice> dev;
    NSString *label_;
    NSString *fname;                 // the kernel's name (logs); set for translated kernels
    id src;                          // the RedNaviMTLFunction it was translated from (translated kernels): variants for other threadgroup lengths are built from it
    unsigned ntg;                    // threadgroup buffers ([[threadgroup(n)]]) the translator reported (logs)
    uint32_t tgBuilt[RN_TG_SLOTS];   // the length of threadgroup buffer n this module was built with (0: the translator's default)
    NSMutableDictionary *variants;   // lengths (NSData of uint32_t[RN_TG_SLOTS]) -> the pipeline built with them
}
@end
@implementation RedNaviMTLComputePipelineState
- (MTLResourceID)gpuResourceID { MTLResourceID r = {0}; return r; }
+ (void)load { class_addProtocol(self, @protocol(MTLComputePipelineState)); }
- (void)dealloc { if (c) rn_vk_compute_destroy(rn_vk_shared(), c); }
- (id<MTLDevice>)device { return dev; }
- (NSString *)label { return label_; }
- (void)setLabel:(NSString *)l { label_ = [l copy]; }
- (NSUInteger)maxTotalThreadsPerThreadgroup { return 1024; }
- (NSUInteger)threadExecutionWidth { return 32; }
- (NSUInteger)staticThreadgroupMemoryLength { return 0; }
- (BOOL)supportsIndirectCommandBuffers { return NO; }
@end

// Binding slots an encoder keeps per stage, for buffers, textures and samplers alike: 31 is the buffer limit the device reports (maxVertexBuffers, maxFragmentBuffers). The table had 16 and
// dropped every binding above it without a word, so a shader that reads index 16 or more failed with "no buffer bound". Textures 31 to 127 (the device reports 128) are still dropped, now logged.
static BOOL rn_slot_ok(NSUInteger index, const char *what) {
    if (index < RN_MTL_SLOTS) return YES;
    static unsigned said;
    if (said++ < 8) rn_log("%s binding at index %lu dropped: the encoder keeps %d slots", what, (unsigned long)index, RN_MTL_SLOTS);
    return NO;
}

// The resources a Metal encoder has bound, turned into the rn_vk arguments of a pipeline's bindings (compute, vertex and fragment stages all use it). Returns an error text or nil.
// setBytes data becomes a small buffer that is kept in `temps` until the work is done.
// One per committing thread: it is emptied after the batch has ended, when another thread's batch may already be recording.
static NSMutableArray *rn_batch_keep(void) {
    NSMutableDictionary *d = [NSThread currentThread].threadDictionary;
    NSMutableArray *k = d[@"rn_batch_keep"];
    if (!k) d[@"rn_batch_keep"] = k = [NSMutableArray new];
    return k;
}
// A texture of zeros for a texture argument with nothing behind it, by the translator's dimension (rn_air_binding.dim): 3D 1 x 1 x 2, a 2D array of one slice, otherwise 2D 1 x 1.
// Made once each; they are never written.
static rn_vk_image *rn_null_image(unsigned dim) {
    static rn_vk_image *img[4];
    static os_unfair_lock lock = OS_UNFAIR_LOCK_INIT;
    const int k = (dim & RN_AIR_DIM_MS) ? 3 : dim == 2 ? 1 : dim == 9 ? 2 : 0;   // 3: a texture2d_ms, 1 x 1 with the lowest sample count above one that the card has
    os_unfair_lock_lock(&lock);
    if (!img[k]) {
        rn_vk *vk = rn_vk_shared();
        if (vk && k == 3) { uint32_t n = 2; while (n <= 64 && !(rn_vk_sample_counts(vk) & n)) n <<= 1; img[k] = n <= 64 ? rn_vk_image_create_ms(vk, RN_VK_RGBA8, 1, 1, n) : NULL; }
        else img[k] = vk ? rn_vk_image_create_layers(vk, RN_VK_RGBA8, 1, 1, k == 1 ? 2 : 1, k == 2) : NULL;
    }
    os_unfair_lock_unlock(&lock);
    return img[k];
}
static NSString *rn_bind_args(id<MTLDevice> dev, unsigned n, const unsigned *kind, const unsigned *mi, RedNaviMTLBuffer *const *bufs, const uint64_t *offs, NSData *const *bytesAt,
                              RedNaviMTLTexture *const *texs, RedNaviMTLSamplerState *const *samps, rn_vk_arg *av, NSMutableArray *temps, rn_vk *arena) {
    for (unsigned i = 0; i < n; i++) {
        const unsigned m = mi[i];
        switch (kind[i] & 0xff) {
        case RN_VK_BUFFER:
            if ((kind[i] >> 8) & RN_AIR_DIM_ADDRESS_TABLE) {
                // the GPU addresses of the buffers the app bound (rn_air.h): for a kernel that passes the address of one of its buffers on
                uint64_t tbl[2 * 32] = {0};
                rn_vk *vkd = rn_vk_shared();
                for (unsigned j = 0; j < RN_MTL_SLOTS && j < 32; j++) if (bufs[j] && vkd) tbl[j] = tbl[32 + j] = rn_vk_buffer_address(vkd, bufs[j]->b) + offs[j];
                if (arena && !rn_vk_batch_bytes(arena, tbl, sizeof(tbl), &av[i].buffer, &av[i].offset)) break;   // 0: the table is in the arena. The test was inverted: a table copied into the arena went on into a 512-byte buffer of its own with the arena's offset (llama.cpp, 2026-12-08)
                RedNaviMTLBuffer *t = [[RedNaviMTLBuffer alloc] initWithDevice:dev length:sizeof(tbl) options:0];
                if (!t) return @"no memory for the buffer address table";
                memcpy(rn_vk_buffer_contents(t->b), tbl, sizeof(tbl));
                [temps addObject:t];
                av[i].buffer = t->b;
                break;
            }
            if (m < RN_MTL_SLOTS && bufs[m]) { av[i].buffer = bufs[m]->b; av[i].offset = offs[m]; break; }
            if (m < RN_MTL_SLOTS && bytesAt[m]) {
                if (arena && !rn_vk_batch_bytes(arena, CFDataGetBytePtr((__bridge CFDataRef)bytesAt[m]), bytesAt[m].length, &av[i].buffer, &av[i].offset)) break;   // not -bytes: ARC retains and autoreleases the object around it
                RedNaviMTLBuffer *t = [[RedNaviMTLBuffer alloc] initWithDevice:dev length:bytesAt[m].length options:0];
                if (!t) return @"no memory for constant data";
                memcpy(rn_vk_buffer_contents(t->b), bytesAt[m].bytes, bytesAt[m].length);
                [temps addObject:t];
                av[i].buffer = t->b;
                break;
            }
            {
                // Nothing bound: Metal lets an app leave a buffer of the function unbound when the code does not reach it, and AppleMetalOpenGLRenderer does so with the uniform
                // buffer of a GL program that has no uniforms (2026-11-21). The translator still lists the argument, so it gets a buffer of zeros, made once per process.
                static RedNaviMTLBuffer *zeros;
                static dispatch_once_t once;
                dispatch_once(&once, ^{ zeros = [[RedNaviMTLBuffer alloc] initWithDevice:dev length:65536 options:0]; if (zeros) memset(rn_vk_buffer_contents(zeros->b), 0, 65536); });
                if (!zeros) return [NSString stringWithFormat:@"no buffer bound at index %u", m];
                av[i].buffer = zeros->b;
                av[i].offset = 0;
                break;
            }
        case RN_AIR_COLOR_INPUT: break;                      // framebuffer fetch: the render target, set by the pass (runRenderPass)
        case RN_AIR_NULL_TEXTURE: {
            // a placeholder the translator adds for a texture that is absent in this variant: a texture of zeros of the dimension the shader declares (2D 1 x 1, or 3D 1 x 1 x 2), made once
            if (!(av[i].image = rn_null_image(kind[i] >> 8))) return @"no memory for a placeholder texture";
            break;
        }
        case RN_VK_SAMPLED_IMAGE:
        case RN_VK_STORAGE_IMAGE:
            // A texture2d_ms argument takes a multisample texture and any other texture argument a plain one: Vulkan's image type must match the shader's, and a mismatch is not
            // checked by the card (undefined results). The draw is refused instead.
            if (m < RN_MTL_SLOTS && texs[m] && texs[m]->img && (((kind[i] >> 8) & RN_AIR_DIM_MS) != 0) != (rn_vk_image_samples(texs[m]->img) > 1))
                return [NSString stringWithFormat:@"texture at index %u has %u samples, the shader declares a %s texture", m, rn_vk_image_samples(texs[m]->img), ((kind[i] >> 8) & RN_AIR_DIM_MS) ? "multisample" : "single-sample"];
            if (m < RN_MTL_SLOTS && texs[m]) { rn_vk_image *dv = rn_display_vram_peek((__bridge void *)texs[m]); av[i].image = dv ? dv : texs[m]->img; if (rn_diag && getenv("RN_EXP_NULL_F0") && m == 0 && (kind[i] & 0xff) == RN_VK_SAMPLED_IMAGE && texs[m]->w == 256) { static rn_vk_image *z; if (!z) z = rn_vk_image_create(rn_vk_shared(), RN_VK_BGRA8, 256, 256); av[i].image = z; } break; }
            // Nothing bound: AppleMetalOpenGLRenderer leaves a texture unit of its fixed-function shaders unbound when no GL texture is there (2026-11-21); Metal does not check it.
            // A sampled image gets a texture of zeros of the shader's dimension.
            if ((kind[i] & 0xff) == RN_VK_SAMPLED_IMAGE && (av[i].image = rn_null_image(kind[i] >> 8))) break;
            return [NSString stringWithFormat:@"no texture bound at index %u", m];
        case RN_VK_SAMPLER:
            if (m < RN_MTL_SLOTS && samps[m]) { av[i].sampler = samps[m]->s; break; }
            {   // nothing bound (an unbound GL texture unit, as for textures above): a nearest, clamp-to-edge sampler, made once
                static rn_vk_sampler *def;
                static dispatch_once_t once;
                dispatch_once(&once, ^{ rn_vk *vk = rn_vk_shared(); rn_vk_sampler_desc sd = {0, 0, 0, {1, 1, 1}, 0, 0, 0.0f, 1000.0f}; def = vk ? rn_vk_sampler_create(vk, &sd) : NULL; });
                if (def) { av[i].sampler = def; break; }
            }
            return [NSString stringWithFormat:@"no sampler state bound at index %u", m];
        default: break;
        }
    }
    return nil;
}

// forward: defined with the argument encoder (rn_mtl3_argbuf.inc)
@class RNDispatch;
static void rn_use_argument_buffer_textures(RNDispatch *d);

// One recorded dispatch.
@interface RNDispatch : NSObject {
@public
    RedNaviMTLComputePipelineState *pso;
    RedNaviMTLBuffer *bufs[RN_MTL_SLOTS];
    uint64_t offs[RN_MTL_SLOTS];
    NSData *bytesAt[RN_MTL_SLOTS];
    RedNaviMTLTexture *texs[RN_MTL_SLOTS];
    RedNaviMTLSamplerState *samps[RN_MTL_SLOTS];
    uint8_t push[128];
    uint32_t pushLen;
    MTLSize groups, threads, tpt;     // threads: the whole grid in threads
}
@end
@implementation RNDispatch
@end

// ---------------------------------------------------------------------------------------------------------------------------------------- render pipelines and passes

// A render pipeline: the translated modules and their bindings are kept, the Vulkan pipeline is made per primitive type (Vulkan fixes the topology in the pipeline, Metal passes it
// with the draw); the triangle list is made at once so that a module RADV refuses is found when the state is created.

// MTLVertexFormat to a VkFormat number (0: not supported). Small integer formats become the "scaled" Vulkan formats (the shader reads floats, as Metal converts them);
// 32-bit integers stay integers.
static unsigned rn_vk_vertex_format(MTLVertexFormat f) {
    switch (f) {
    case MTLVertexFormatUChar: return 11;           case MTLVertexFormatUChar2: return 18;          case MTLVertexFormatUChar3: return 25;          case MTLVertexFormatUChar4: return 39;
    case MTLVertexFormatChar: return 12;            case MTLVertexFormatChar2: return 19;           case MTLVertexFormatChar3: return 26;           case MTLVertexFormatChar4: return 40;
    case MTLVertexFormatUCharNormalized: return 9;  case MTLVertexFormatUChar2Normalized: return 16; case MTLVertexFormatUChar3Normalized: return 23; case MTLVertexFormatUChar4Normalized: return 37;
    case MTLVertexFormatCharNormalized: return 10;  case MTLVertexFormatChar2Normalized: return 17; case MTLVertexFormatChar3Normalized: return 24; case MTLVertexFormatChar4Normalized: return 38;
    case MTLVertexFormatUChar4Normalized_BGRA: return 44;
    case MTLVertexFormatUShort: return 72;          case MTLVertexFormatUShort2: return 79;         case MTLVertexFormatUShort3: return 86;         case MTLVertexFormatUShort4: return 93;
    case MTLVertexFormatShort: return 73;           case MTLVertexFormatShort2: return 80;          case MTLVertexFormatShort3: return 87;          case MTLVertexFormatShort4: return 94;
    case MTLVertexFormatUShortNormalized: return 70; case MTLVertexFormatUShort2Normalized: return 77; case MTLVertexFormatUShort3Normalized: return 84; case MTLVertexFormatUShort4Normalized: return 91;
    case MTLVertexFormatShortNormalized: return 71; case MTLVertexFormatShort2Normalized: return 78; case MTLVertexFormatShort3Normalized: return 85; case MTLVertexFormatShort4Normalized: return 92;
    case MTLVertexFormatHalf: return 76;            case MTLVertexFormatHalf2: return 83;           case MTLVertexFormatHalf3: return 90;           case MTLVertexFormatHalf4: return 97;
    case MTLVertexFormatFloat: return 100;          case MTLVertexFormatFloat2: return 103;         case MTLVertexFormatFloat3: return 106;         case MTLVertexFormatFloat4: return 109;
    case MTLVertexFormatInt: return 99;             case MTLVertexFormatInt2: return 102;           case MTLVertexFormatInt3: return 105;           case MTLVertexFormatInt4: return 108;
    case MTLVertexFormatUInt: return 98;            case MTLVertexFormatUInt2: return 101;          case MTLVertexFormatUInt3: return 104;          case MTLVertexFormatUInt4: return 107;
    default: return 0;
    }
}

// The located variables of one storage class (1 Input, 3 Output) that carry a name (OpName): the varyings of a stage under their Metal names, which the translator writes.
typedef struct { const char *name; uint32_t loc; size_t locWord; } rn_varying;
static unsigned rn_spv_varyings(NSData *spv, uint32_t cls, rn_varying out[32]) {
    const uint32_t *w = spv.bytes; const size_t n = spv.length / 4;
    if (n < 5 || w[0] != 0x07230203 || !w[3] || w[3] > (1u << 22)) return 0;
    const uint32_t bound = w[3];
    size_t *name = calloc(bound, sizeof(size_t)), *loc = calloc(bound, sizeof(size_t));      // word index of the OpName text and of the Location value, by id
    unsigned c = 0;
    for (size_t i = 5; name && loc && i < n; ) {
        const uint32_t op = w[i] & 0xffff, wc = w[i] >> 16;
        if (!wc || i + wc > n) break;
        if (op == 5 && wc >= 3 && w[i + 1] < bound && memchr(w + i + 2, 0, (wc - 2) * 4)) name[w[i + 1]] = i + 2;     // OpName id text
        else if (op == 71 && wc >= 4 && w[i + 2] == 30 && w[i + 1] < bound) loc[w[i + 1]] = i + 3;                    // OpDecorate id Location n
        else if (op == 59 && wc >= 4 && w[i + 3] == cls && w[i + 2] < bound && name[w[i + 2]] && loc[w[i + 2]] && c < 32)
            out[c++] = (rn_varying){(const char *)(w + name[w[i + 2]]), w[loc[w[i + 2]]], loc[w[i + 2]]};
        i += wc;
    }
    free(name); free(loc);
    return c;
}
// Metal pairs the outputs of a vertex function with the inputs of a fragment function by name; the translator numbers those of each function in its own order. A fragment function that
// leaves out an output the vertex function writes then read the wrong ones: the text of Chromium's Ganesh renderer over ANGLE took the atlas index, 0, for its colour and was invisible
// (the Minecraft launcher, 2026-12-26). The fragment inputs get the locations of the outputs of the same name; when one has no such output the module is left as it is.
static NSData *rn_spv_match_varyings(NSData *vs, NSData *fs) {
    rn_varying vo[32], fi[32];
    const unsigned nv = rn_spv_varyings(vs, 3, vo), nf = rn_spv_varyings(fs, 1, fi);
    NSMutableData *m = nil;
    for (unsigned i = 0; i < nf; i++) {
        unsigned k = 0;
        while (k < nv && strcmp(vo[k].name, fi[i].name)) k++;
        if (k == nv) return fs;
        if (vo[k].loc == fi[i].loc) continue;
        if (!m) m = [fs mutableCopy];
        ((uint32_t *)m.mutableBytes)[fi[i].locWord] = vo[k].loc;
    }
    return m ?: fs;
}
// The numeric type of each vertex shader input by its Location, read from the SPIR-V: 0 float (or not found), 1 unsigned, 2 signed integer. Metal converts a vertex attribute to the
// type the shader declares (UChar into a uint input stays an integer, into a float input becomes a float); Vulkan takes the type from the format, so an integer input needs the
// UINT or SINT format where rn_vk_vertex_format gives the scaled one (Kitty's cell attributes through the OpenGL renderer are UChar and UInt into uint inputs).
static void rn_spv_input_types(NSData *spv, uint8_t types[16]) {
    memset(types, 0, 16);
    const uint32_t *w = spv.bytes; const size_t n = spv.length / 4;
    if (n < 5 || w[0] != 0x07230203) return;
    const uint32_t bound = w[3];
    if (!bound || bound > (1u << 22)) return;
    uint32_t *loc = calloc(bound, 4), *ptr = calloc(bound, 4), *kind = calloc(bound, 4);   // loc: Location + 1; ptr: pointee of an Input pointer type; kind: 1 uint, 2 int, 3 float, or a vector's component type + 0x100
    for (size_t i = 5; loc && ptr && kind && i < n; ) {
        const uint32_t op = w[i] & 0xffff, wc = w[i] >> 16;
        if (!wc || i + wc > n) break;
        if (op == 71 && wc >= 4 && w[i + 2] == 30 && w[i + 1] < bound) loc[w[i + 1]] = w[i + 3] + 1;                 // OpDecorate id Location n
        else if (op == 21 && wc >= 4 && w[i + 1] < bound) kind[w[i + 1]] = w[i + 3] ? 2 : 1;                         // OpTypeInt id width signedness
        else if (op == 22 && wc >= 3 && w[i + 1] < bound) kind[w[i + 1]] = 3;                                        // OpTypeFloat
        else if (op == 23 && wc >= 4 && w[i + 1] < bound && w[i + 2] < bound) kind[w[i + 1]] = 0x100 | (kind[w[i + 2]] & 0xff);   // OpTypeVector id component count
        else if (op == 32 && wc >= 4 && w[i + 2] == 1 && w[i + 1] < bound) ptr[w[i + 1]] = w[i + 3] + 1;             // OpTypePointer id Input type
        i += wc;
    }
    // OpVariable (result type, id, storage class Input 1) comes after the decorations and types, in a second pass
    for (size_t i = 5; loc && ptr && kind && i < n; ) {
        const uint32_t op = w[i] & 0xffff, wc = w[i] >> 16;
        if (!wc || i + wc > n) break;
        if (op == 59 && wc >= 4 && w[i + 3] == 1 && w[i + 1] < bound && w[i + 2] < bound && loc[w[i + 2]] && loc[w[i + 2]] <= 16 && ptr[w[i + 1]]) {
            const uint32_t t = ptr[w[i + 1]] - 1, k = t < bound ? kind[t] & 0xff : 0;
            types[loc[w[i + 2]] - 1] = k == 1 ? 1 : k == 2 ? 2 : 0;
        }
        i += wc;
    }
    free(loc); free(ptr); free(kind);
}
// The integer variant of a scaled VkFormat (USCALED + 2 is UINT, SSCALED + 2 is SINT, for 8- and 16-bit formats), or the format itself.
static unsigned rn_vk_vertex_format_int(unsigned vf) {
    switch (vf) {
    case 11: case 12: case 18: case 19: case 25: case 26: case 39: case 40: case 72: case 73: case 79: case 80: case 86: case 87: case 93: case 94: return vf + 2;
    default: return vf;
    }
}

// MTLBlendFactor / MTLBlendOperation / MTLColorWriteMask to Vulkan's values.
static int rn_vk_blend_factor(MTLBlendFactor f, unsigned *out) {
    switch (f) {
    case MTLBlendFactorZero: *out = 0; return 1;                       case MTLBlendFactorOne: *out = 1; return 1;
    case MTLBlendFactorSourceColor: *out = 2; return 1;                case MTLBlendFactorOneMinusSourceColor: *out = 3; return 1;
    case MTLBlendFactorDestinationColor: *out = 4; return 1;           case MTLBlendFactorOneMinusDestinationColor: *out = 5; return 1;
    case MTLBlendFactorSourceAlpha: *out = 6; return 1;                case MTLBlendFactorOneMinusSourceAlpha: *out = 7; return 1;
    case MTLBlendFactorDestinationAlpha: *out = 8; return 1;           case MTLBlendFactorOneMinusDestinationAlpha: *out = 9; return 1;
    case MTLBlendFactorBlendColor: *out = 10; return 1;                case MTLBlendFactorOneMinusBlendColor: *out = 11; return 1;
    case MTLBlendFactorBlendAlpha: *out = 12; return 1;                case MTLBlendFactorOneMinusBlendAlpha: *out = 13; return 1;
    case MTLBlendFactorSourceAlphaSaturated: *out = 14; return 1;
    case MTLBlendFactorSource1Color: *out = 15; return 1;              case MTLBlendFactorOneMinusSource1Color: *out = 16; return 1;   // dual-source (dualSrcBlend)
    case MTLBlendFactorSource1Alpha: *out = 17; return 1;              case MTLBlendFactorOneMinusSource1Alpha: *out = 18; return 1;
    default: return 0;
    }
}
static int rn_vk_blend_op(MTLBlendOperation o, unsigned *out) {
    switch (o) {
    case MTLBlendOperationAdd: *out = 0; return 1;                     case MTLBlendOperationSubtract: *out = 1; return 1;
    case MTLBlendOperationReverseSubtract: *out = 2; return 1;         case MTLBlendOperationMin: *out = 3; return 1;
    case MTLBlendOperationMax: *out = 4; return 1;
    default: return 0;
    }
}
static unsigned rn_vk_write_mask(MTLColorWriteMask m) {
    return ((m & MTLColorWriteMaskRed) ? 1u : 0) | ((m & MTLColorWriteMaskGreen) ? 2u : 0) | ((m & MTLColorWriteMaskBlue) ? 4u : 0) | ((m & MTLColorWriteMaskAlpha) ? 8u : 0);
}

@interface RedNaviMTLRenderPipelineState : NSObject {
@public
    BOOL discard;                                   // a vertex-only pipeline with rasterization off: nothing reaches a pass, so its draws are skipped (the vertex function's own stores are not run)
    BOOL openglClip;                                // MTLRenderPipelineDescriptor.openGLModeEnabled: clip z to [-w, w] (OpenGL's clip space)
    NSData *spv[2];                                 // vertex, fragment
    unsigned n[2], kind[2][RN_VK_MAX_BINDINGS], mi[2][RN_VK_MAX_BINDINGS];
    rn_vk_binding binds[2][RN_VK_MAX_BINDINGS];
    rn_vk_sampler_desc sampl[2][RN_VK_MAX_BINDINGS];
    unsigned nt;
    int tfmt[8];
    int dfmt;                                        // RN_VK_D16, D32 or D32S8 when the pipeline has a depth or stencil attachment
    unsigned samples;                                // rasterSampleCount (1: plain targets)
    rn_vk_blend blend[8];
    NSString *names[2];                              // vertex and fragment function names (for logs)
    uint32_t spvHash[2];                             // FNV-1a of each stage's SPIR-V: names a module in logs (the files of RN_DUMP_SPV, the report of a failed batch)
    NSString *variant[2];                            // per stage: the function constants it was specialised with and the kinds of its bindings (pass dumps)
    unsigned nvattr, nvlayout;
    rn_vk_vattr vattr[16];
    rn_vk_vlayout vlayout[16];
    rn_vk_render *byKey[5 * 6];                     // by primitive type, cull mode and winding
    NSMutableDictionary<NSNumber *, NSValue *> *variants;   // the same, for a pass whose targets have other formats than the descriptor named (macOS 26 draws a pipeline made for a 10-bit target into 8-bit ones)

    NSArray<NSDictionary *> *args[2];                // per stage: the arguments for the reflection (rn_render_reflection)

    id<MTLDevice> dev;
    NSString *label_;
}
- (rn_vk_render *)renderForPrimitive:(unsigned)prim cull:(unsigned)cull clockwise:(BOOL)cw;
- (rn_vk_render *)renderForPrimitive:(unsigned)prim cull:(unsigned)cull clockwise:(BOOL)cw targets:(const int *)fm count:(unsigned)n;
@end
@implementation RedNaviMTLRenderPipelineState
+ (void)load { class_addProtocol(self, @protocol(MTLRenderPipelineState)); }
- (void)dealloc {
    for (int i = 0; i < 5 * 6; i++) if (byKey[i]) rn_vk_render_destroy(rn_vk_shared(), byKey[i]);
    for (NSValue *v in variants.allValues) rn_vk_render_destroy(rn_vk_shared(), (rn_vk_render *)v.pointerValue);
}
- (id<MTLDevice>)device { return dev; }
- (NSString *)label { return label_; }
- (void)setLabel:(NSString *)l { label_ = [l copy]; }
- (NSUInteger)maxTotalThreadsPerThreadgroup { return 0; }
- (BOOL)threadgroupSizeMatchesTileSize { return NO; }
- (NSUInteger)imageblockSampleLength { return 0; }
- (BOOL)supportsIndirectCommandBuffers { return NO; }
- (MTLResourceID)gpuResourceID { MTLResourceID r = {0}; return r; }
- (rn_vk_render *)renderForPrimitive:(unsigned)prim cull:(unsigned)cull clockwise:(BOOL)cw {
    if (prim > 4 || cull > 2) return NULL;
    const unsigned key = prim * 6 + cull * 2 + (cw ? 1 : 0);
    if (byKey[key]) return byKey[key];
    rn_vk *vk = rn_vk_shared();
    if (!vk) return NULL;
    rn_vk_render_desc d;
    memset(&d, 0, sizeof(d));
    d.vs = spv[0].bytes; d.vs_bytes = spv[0].length; d.fs = spv[1].bytes; d.fs_bytes = spv[1].length;
    d.nvbind = n[0]; d.vbinds = binds[0]; d.nfbind = n[1]; d.fbinds = binds[1];
    d.depth_format = dfmt; d.samples = samples; d.opengl_clip = openglClip ? 1 : 0; d.ntargets = nt; d.topology = prim; d.cull_mode = cull; d.front_clockwise = cw;
    for (unsigned i = 0; i < nt; i++) { d.target_formats[i] = tfmt[i]; d.blend[i] = blend[i]; }
    d.nvattr = nvattr; d.vattrs = vattr; d.nvlayout = nvlayout; d.vlayouts = vlayout;
    byKey[key] = rn_vk_render_create(vk, &d);
    return byKey[key];
}
// A pass can draw a pipeline into targets of other formats than its descriptor named (macOS 26: SkyLight's pipelines say 10-bit, the surfaces are 8-bit BGRA). Metal on Apple GPUs
// does not care; a Vulkan render pass does, so the pipeline is made again for the formats the pass has.
- (rn_vk_render *)renderForPrimitive:(unsigned)prim cull:(unsigned)cull clockwise:(BOOL)cw targets:(const int *)fm count:(unsigned)n {
    BOOL same = n == nt;
    for (unsigned i = 0; same && i < n; i++) if (fm[i] <= 0 || fm[i] == tfmt[i]) { if (fm[i] <= 0) return [self renderForPrimitive:prim cull:cull clockwise:cw]; }
    for (unsigned i = 0; same && i < n; i++) if (fm[i] != tfmt[i]) same = NO;
    if (same || n != nt || prim > 4 || cull > 2) return [self renderForPrimitive:prim cull:cull clockwise:cw];
    uint64_t h = 1469598103934665603ull;
    for (unsigned i = 0; i < n; i++) h = (h ^ (uint64_t)fm[i]) * 1099511628211ull;
    NSNumber *vk_ = @(h * 64 + prim * 6 + cull * 2 + (cw ? 1 : 0));
    @synchronized (self) {
        NSValue *have = variants[vk_];
        if (have) return (rn_vk_render *)have.pointerValue;
        rn_vk *vk = rn_vk_shared();
        if (!vk) return NULL;
        rn_vk_render_desc d;
        memset(&d, 0, sizeof(d));
        d.vs = spv[0].bytes; d.vs_bytes = spv[0].length; d.fs = spv[1].bytes; d.fs_bytes = spv[1].length;
        d.nvbind = self->n[0]; d.vbinds = binds[0]; d.nfbind = self->n[1]; d.fbinds = binds[1];
        d.depth_format = dfmt; d.samples = samples; d.opengl_clip = openglClip ? 1 : 0; d.ntargets = nt; d.topology = prim; d.cull_mode = cull; d.front_clockwise = cw;
        for (unsigned i = 0; i < nt; i++) { d.target_formats[i] = fm[i]; d.blend[i] = blend[i]; }
        d.nvattr = nvattr; d.vattrs = vattr; d.nvlayout = nvlayout; d.vlayouts = vlayout;
        rn_vk_render *r = rn_vk_render_create(vk, &d);
        if (!variants) variants = [NSMutableDictionary new];
        if (r) variants[vk_] = [NSValue valueWithPointer:r];
        static int said; if (rn_log && said++ < 12) rn_log("render pipeline %s / %s made again for the pass's target formats (descriptor %d, pass %d): %s", names[0].UTF8String, names[1].UTF8String, tfmt[0], fm[0], r ? "ok" : "RADV refused");
        return r;
    }
}
@end

// One recorded draw: the pipeline and what was bound to each stage at that time.
@interface RNDraw : NSObject {
@public
    RedNaviMTLRenderPipelineState *pso;
    // The bindings are kept alive by hand, only the slots that are set (rn_draw_keep, -dealloc): as strong arrays of 4 x 62 slots the compiler retained, released and destroyed every slot of every
    // draw, 250 to 750 calls for the 2000 draws of a stress-test frame. __unsafe_unretained: the owner is this object.
    __unsafe_unretained RedNaviMTLBuffer *bufs[2][RN_MTL_SLOTS];
    uint64_t offs[2][RN_MTL_SLOTS];
    __unsafe_unretained NSData *bytesAt[2][RN_MTL_SLOTS];
    __unsafe_unretained RedNaviMTLTexture *texs[2][RN_MTL_SLOTS];
    __unsafe_unretained RedNaviMTLSamplerState *samps[2][RN_MTL_SLOTS];
    BOOL hasViewport, hasScissor, hasBlendColor;
    float blendColor[4];
    double viewport[6];
    uint32_t scissor[4];
    unsigned prim, vertexStart, vertexCount, instanceCount, baseInstance;
    unsigned cull;                                   // MTLCullMode
    BOOL clockwise;
    rn_vk_ds ds;                                     // depth stencil state at the time of the draw
    RedNaviMTLBuffer *indexBuf;                      // indexed draws: vertexCount is the index count
    uint64_t indexOffset;
    BOOL index32;
    int32_t baseVertex;
}
@end
@implementation RNDraw
- (void)dealloc {
    for (int st = 0; st < 2; st++) for (int i = 0; i < RN_MTL_SLOTS; i++) {
        if (bufs[st][i]) CFRelease((__bridge CFTypeRef)bufs[st][i]);
        if (bytesAt[st][i]) CFRelease((__bridge CFTypeRef)bytesAt[st][i]);
        if (texs[st][i]) CFRelease((__bridge CFTypeRef)texs[st][i]);
        if (samps[st][i]) CFRelease((__bridge CFTypeRef)samps[st][i]);
    }
}
@end

// A depth stencil state: the compare functions and stencil operations in Vulkan's numbers (they are Metal's). The stencil reference values are the encoder's, put in when a draw is recorded.
@interface RedNaviMTLDepthStencilState : NSObject {
@public
    rn_vk_ds ds;
    id<MTLDevice> dev;
    NSString *label_;
}
@end
@implementation RedNaviMTLDepthStencilState
+ (void)load { class_addProtocol(self, @protocol(MTLDepthStencilState)); }
- (id<MTLDevice>)device { return dev; }
- (NSString *)label { return label_; }
- (void)setLabel:(NSString *)l { label_ = [l copy]; }
@end

// Selectors that Metal and its clients send to the plug-in's objects and that the plug-in does not implement (private SPI of the Apple classes: -[MTLTexture protectionOptions] from
// QuartzCore's MetalContext, found with ca_renderer_test): an unrecognized selector throws, which ends the process, so they are answered with a zero of the right kind and logged. The
// kind comes from the Metal protocols (public and SPI) when one declares the selector, else it is an integer. Struct results are not handled (a zero in the integer registers).
static uintptr_t rn_stub_int(id self, SEL _cmd) { return 0; }
static float rn_stub_float(id self, SEL _cmd) { return 0; }
static double rn_stub_double(id self, SEL _cmd) { return 0; }
static const char *rn_selector_types(SEL sel) {
    static const char *const protos[] = {"MTLTexture", "MTLTextureSPI", "MTLResource", "MTLResourceSPI", "MTLBuffer", "MTLBufferSPI", "MTLCommandQueue", "MTLCommandQueueSPI", "MTLCommandBuffer",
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

// A render pass: its colour attachments with their load actions and the draws, run when the command buffer is committed.
@interface RNRenderPass : NSObject {
@public
    RedNaviMTLTexture *tex[8];
    RedNaviMTLTexture *resolve[8];                   // multisample resolve target of each colour attachment (resolved into on the card after the pass)
    BOOL clear[8], store[8];
    float clearColor[8][4];
    unsigned nt;
    RedNaviMTLTexture *depthTex;                     // depth and stencil attachment, if any
    BOOL clearDepth, clearStencil;
    float depthValue;
    uint32_t stencilValue;
    uint32_t areaW, areaH;                           // renderTargetWidth/Height when smaller than the attachments (0: the whole attachment): the clear and the draws stay inside
    NSMutableArray<RNDraw *> *draws;
}
@end
@implementation RNRenderPass
@end

@class RedNaviMTLCommandBuffer;

@interface RedNaviMTLComputeCommandEncoder : NSObject {
    RedNaviMTLCommandBuffer *cb;
    RedNaviMTLComputePipelineState *pso;
    uint32_t tgLen[RN_TG_SLOTS];                // -setThreadgroupMemoryLength:atIndex:
    RedNaviMTLBuffer *bufs[RN_MTL_SLOTS];
    uint64_t offs[RN_MTL_SLOTS];
    NSData *bytesAt[RN_MTL_SLOTS];
    RedNaviMTLTexture *texs[RN_MTL_SLOTS];
    RedNaviMTLSamplerState *samps[RN_MTL_SLOTS];
    uint8_t push[128];
    uint32_t pushLen;
    NSString *label_;
    BOOL ended;
}
- (instancetype)initWithCommandBuffer:(RedNaviMTLCommandBuffer *)c;
@end


// ---------------------------------------------------------------------------------------------------------------------------------------- events
// MTLEvent / MTLSharedEvent (docs/M6_WINDOWSERVER_STUDY.md: SkyLight and QuartzCore order GPU work with them). The value is a 64-bit integer in a POSIX shared memory object, so that a
// second process that gets the event's handle sees the same value; waiting and listeners poll it. A command buffer runs synchronously at commit, so encodeSignalEvent:value: sets the
// value at its place in the order of the work and encodeWaitForEvent:value: blocks the thread that commits until the value is reached (10 s at most, then the command buffer fails).
@interface RedNaviSharedEventHandle : MTLSharedEventHandle <NSSecureCoding> {
@public
    NSString *shmName;
    NSString *label_;
    id local;
}
@end
@implementation RedNaviSharedEventHandle
+ (BOOL)supportsSecureCoding { return YES; }
- (NSString *)label { return label_; }
- (void)encodeWithCoder:(NSCoder *)c { [c encodeObject:shmName forKey:@"shm"]; [c encodeObject:label_ forKey:@"label"]; }
- (instancetype)initWithCoder:(NSCoder *)c {
    if ((self = [super init])) { shmName = [c decodeObjectOfClass:[NSString class] forKey:@"shm"]; label_ = [c decodeObjectOfClass:[NSString class] forKey:@"label"]; }
    return self;
}
@end

@interface RedNaviMTLSharedEvent : NSObject {
@public
    id<MTLDevice> dev;
    NSString *label_;
    NSString *shmName;
    _Atomic uint64_t *val;
    _Atomic uint64_t committed;                  // the highest value a command buffer committed on this process's commit queue will signal: a wait up to it is satisfied by the queue's order
    BOOL owner;
}
- (instancetype)initWithDevice:(id<MTLDevice>)d shmName:(NSString *)name create:(BOOL)create;
- (BOOL)waitFor:(uint64_t)value timeoutMS:(uint64_t)ms;
@end
@implementation RedNaviMTLSharedEvent
+ (void)load { class_addProtocol(self, @protocol(MTLSharedEvent)); class_addProtocol(self, @protocol(MTLEvent)); }
- (instancetype)initWithDevice:(id<MTLDevice>)d shmName:(NSString *)name create:(BOOL)create {
    if (!(self = [super init])) return nil;
    static _Atomic unsigned counter;
    if (create) name = [NSString stringWithFormat:@"/rnev.%d.%u", getpid(), atomic_fetch_add(&counter, 1)];
    const int fd = shm_open(name.UTF8String, create ? (O_CREAT | O_EXCL | O_RDWR) : O_RDWR, 0600);
    if (fd < 0) {
        // A sandbox without POSIX shared memory (Firefox's GPU process, 2026-12-24): private memory orders the work of this process, only a handle for another process cannot work.
        // Without an event ANGLE failed every WebGL command buffer.
        const int e = errno;
        void *m = create ? mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0) : MAP_FAILED;
        static _Atomic unsigned said; if (atomic_fetch_add(&said, 1) < 8) rn_log("shared event %s: shm_open failed (%d), %s", name.UTF8String, e, m == MAP_FAILED ? "no event" : "usable in this process only");
        if (m == MAP_FAILED) return nil;
        val = m; dev = d;
        return self;
    }
    if (create && ftruncate(fd, 4096) != 0) { close(fd); shm_unlink(name.UTF8String); return nil; }
    void *p = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    if (p == MAP_FAILED) { if (create) shm_unlink(name.UTF8String); return nil; }
    val = p; shmName = name; owner = create; dev = d;
    return self;
}
- (void)dealloc { if (val) munmap((void *)val, 4096); if (owner) shm_unlink(shmName.UTF8String); }
- (id<MTLDevice>)device { return dev; }
- (NSString *)label { return label_; }
- (void)setLabel:(NSString *)l { label_ = [l copy]; }
- (uint64_t)signaledValue { return atomic_load(val); }
- (void)setSignaledValue:(uint64_t)v { atomic_store(val, v); }
- (BOOL)waitFor:(uint64_t)value timeoutMS:(uint64_t)ms {
    const uint64_t deadline = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) + ms * 1000000ull;
    while (atomic_load(val) < value) {
        if (clock_gettime_nsec_np(CLOCK_UPTIME_RAW) >= deadline) return NO;
        usleep(200);
    }
    return YES;
}
- (BOOL)waitUntilSignaledValue:(uint64_t)value timeoutMS:(uint64_t)milliseconds { return [self waitFor:value timeoutMS:milliseconds]; }
- (void)notifyListener:(MTLSharedEventListener *)listener atValue:(uint64_t)value block:(MTLSharedEventNotificationBlock)block {
    dispatch_queue_t q = listener.dispatchQueue ?: dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0);
    MTLSharedEventNotificationBlock b = [block copy];
    // a polling thread per notification; it ends when the value is reached or after a minute
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
        if ([self waitFor:value timeoutMS:60000]) dispatch_async(q, ^{ b((id<MTLSharedEvent>)self, atomic_load(self->val)); });
    });
}
- (MTLSharedEventHandle *)newSharedEventHandle {
    RedNaviSharedEventHandle *h = [RedNaviSharedEventHandle new];
    h->shmName = shmName; h->label_ = label_;
    if (!shmName) h->local = self;               // no shared memory: the handle opens this same event, in this process only
    return h;
}
@end

// A record of a command buffer: signal an event or wait for it.
@interface RNEventOp : NSObject {
@public
    RedNaviMTLSharedEvent *event;
    uint64_t value;
    BOOL wait;
}
@end
@implementation RNEventOp
@end

@interface RedNaviMTLCommandBuffer : NSObject {
@public
    id<MTLCommandQueue> queue;
    id<MTLDevice> dev;
    NSMutableArray *records;                    // RNDispatch and RNRenderPass in the order they were encoded
    NSMutableArray *completed, *scheduled;
    NSMutableArray *presents;                   // drawables to present once the command buffer is done (CAMetalLayer)
    MTLCommandBufferStatus st;
    unsigned directPasses;                      // passes of this command buffer that rendered into the scanout
    size_t scanW, scanH;                        // size of the surface scanSrc belongs to
    rn_vk_image *scanSrc;                       // the card's copy of the surface the last such pass finished: copied into the scanout when the command buffer ends
    BOOL ran;                                   // the body has started
    double gpuStart, gpuEnd, hostStart, commitT, bodyEndT, sigT, runT, lockedT; _Atomic int signaled_;         // GPUStartTime and GPUEndTime: the card's span of the body's submits, else the body's own span
    uint32_t scanId, scanSlot, scanHead;        // the IOSurface, leased display slot (0..2), and head (0 or 1) for staged frames
    BOOL scanStaged;                            // scanSlot holds a lease
    BOOL scanCopied;                            // the scanout copy was recorded in the batch
    BOOL handlersRun;                           // the completed handlers have been called
    BOOL useCounted;                            // rednavi-usecount: the surfaces of queuedTex had their use count raised at the commit
    BOOL asyncIntermediate_;                    // WindowServer intermediate render-only CB: skip QuartzCore's 128-pass finish() waitUntilCompleted
    NSArray *queuedTex;                       // the textures counted as in use from the commit until the body has run (rn_tex_wait_idle)
    NSError *err;
    NSString *label_;
    dispatch_semaphore_t done;
    dispatch_semaphore_t schedDone;             // signalled by publishScheduled
    BOOL schedPublished;                        // guarded by @synchronized(scheduled)
    NSMutableDictionary *userDict_;             // MPS keeps its per-command-buffer state here
}
- (NSMutableDictionary *)userDictionary;
- (instancetype)initWithQueue:(id<MTLCommandQueue>)q device:(id<MTLDevice>)d;
- (void)runRenderPass:(RNRenderPass *)rp;
- (void)fail:(NSString *)why;
- (void)commitBody;
@end

@implementation RedNaviMTLComputeCommandEncoder
+ (void)load { class_addProtocol(self, @protocol(MTLComputeCommandEncoder)); class_addProtocol(self, @protocol(MTLCommandEncoder)); }
- (instancetype)initWithCommandBuffer:(RedNaviMTLCommandBuffer *)c { if ((self = [super init])) cb = c; return self; }
- (id<MTLDevice>)device { return cb->dev; }
- (NSString *)label { return label_; }
- (void)setLabel:(NSString *)l { label_ = [l copy]; }
- (MTLDispatchType)dispatchType { return MTLDispatchTypeSerial; }
- (void)setComputePipelineState:(id<MTLComputePipelineState>)state { pso = (RedNaviMTLComputePipelineState *)state; }
- (void)setBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index {
    if (!rn_slot_ok(index, "buffer")) return;
    bufs[index] = (RedNaviMTLBuffer *)buffer;
    offs[index] = offset;
    bytesAt[index] = nil;
}
// A new offset for the buffer already bound at the index (MoltenVK moves through its buffers this way). Without it the offset of the previous binding stayed, and llama.cpp's first
// dispatches failed with an offset past the end of the buffer (2026-12-08).
- (void)setBufferOffset:(NSUInteger)offset atIndex:(NSUInteger)index {
    if (rn_slot_ok(index, "buffer") && bufs[index]) offs[index] = offset;
}
- (void)setBuffers:(const id<MTLBuffer> __unsafe_unretained [])buffers offsets:(const NSUInteger [])offsets withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; i++) [self setBuffer:buffers[i] offset:offsets[i] atIndex:range.location + i];
}
// Constant data. A hand-made SPIR-V pipeline has push constants at one index; for a translated kernel every [[buffer(n)]] is a storage buffer, also the one the app fills with
// setBytes, so the bytes are kept and turned into a small buffer when the command buffer runs.
- (void)setBytes:(const void *)bytes length:(NSUInteger)length atIndex:(NSUInteger)index {
    if (!rn_slot_ok(index, "buffer")) return;
    if (pso && index == pso->pushIndex) {
        if (length > sizeof(push)) length = sizeof(push);
        memcpy(push, bytes, length);
        pushLen = (uint32_t)length;
        return;
    }
    bytesAt[index] = [NSData dataWithBytes:bytes length:length];
    bufs[index] = nil;
}
- (void)setTexture:(id<MTLTexture>)texture atIndex:(NSUInteger)index {
    if (rn_slot_ok(index, "texture")) texs[index] = (RedNaviMTLTexture *)texture;
}
- (void)setThreadgroupMemoryLength:(NSUInteger)length atIndex:(NSUInteger)index {
    // the module holds each threadgroup buffer at a fixed length (the translator's default is 2048 bytes): the dispatch picks a pipeline built with the lengths set here (rn_pso_for_tg)
    if (index < RN_TG_SLOTS) tgLen[index] = (uint32_t)length;
    else rn_log("setThreadgroupMemoryLength: index %lu is past the %d slots kept", (unsigned long)index, RN_TG_SLOTS);
}
- (void)setTextures:(const id<MTLTexture> __unsafe_unretained [])textures withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; i++) [self setTexture:textures[i] atIndex:range.location + i];
}
- (void)setSamplerState:(id<MTLSamplerState>)sampler atIndex:(NSUInteger)index {
    if (rn_slot_ok(index, "sampler")) samps[index] = (RedNaviMTLSamplerState *)sampler;
}
- (void)setSamplerStates:(const id<MTLSamplerState> __unsafe_unretained [])samplers withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; i++) [self setSamplerState:samplers[i] atIndex:range.location + i];
}
- (void)setSamplerState:(id<MTLSamplerState>)sampler lodMinClamp:(float)lodMinClamp lodMaxClamp:(float)lodMaxClamp atIndex:(NSUInteger)index { [self setSamplerState:sampler atIndex:index]; }
- (void)record:(MTLSize)groups grid:(MTLSize)threads threads:(MTLSize)tpt {
    if (!pso) { rn_log("dispatch without a pipeline state"); return; }
    RNDispatch *d = [RNDispatch new];
    d->pso = pso->src && pso->ntg ? rn_pso_for_tg(pso, tgLen) : pso;   // the length set stays for later pipelines of the encoder, which need not use it
    {   // once per kernel: where its buffers live (an atomic on host memory crosses PCIe), and threadgroup lengths a pipeline without variants cannot honour
        static NSMutableSet *seen; static dispatch_once_t once; dispatch_once(&once, ^{ seen = [NSMutableSet set]; });
        NSString *nm = pso->fname ? pso->fname : @"?";
        BOOL first; @synchronized (seen) { first = ![seen containsObject:nm]; if (first) [seen addObject:nm]; }
        if (first) {
            NSMutableString *m = [NSMutableString string];
            for (unsigned i = 0; i < RN_MTL_SLOTS; i++) {
                RedNaviMTLBuffer *x = bufs[i];
                if (!x) continue;
                const BOOL inHeap = x->backing != nil;
                const BOOL vram = inHeap ? rn_vk_buffer_is_vram(x->backing->b) : rn_vk_buffer_is_vram(x->b);
                const BOOL devl = rn_vk_buffer_is_device(inHeap ? x->backing->b : x->b);
                [m appendFormat:@" [%u] %lu bytes storage %lu%s %s", i, (unsigned long)x->len, (unsigned long)((x->options & MTLResourceStorageModeMask) >> MTLResourceStorageModeShift),
                                inHeap ? " heap" : "", devl ? "device" : vram ? "vram" : x->userPtr ? "nocopy" : "host"];
            }
            for (unsigned i = 0; i < RN_TG_SLOTS; i++) if (tgLen[i]) [m appendFormat:@" threadgroup[%u] %u bytes%s (%u reported)", i, tgLen[i], !pso->ntg || d->pso->tgBuilt[i] == tgLen[i] ? "" : " NOT honoured", pso->ntg];
            rn_log("kernel %s buffers:%s", nm.UTF8String, m.UTF8String);
        }
    }
    for (unsigned i = 0; i < RN_MTL_SLOTS; i++) { d->bufs[i] = bufs[i]; d->offs[i] = offs[i]; d->bytesAt[i] = bytesAt[i]; d->texs[i] = texs[i]; d->samps[i] = samps[i]; }
    memcpy(d->push, push, sizeof(push));
    d->pushLen = pushLen;
    d->groups = groups;
    d->threads = threads;
    d->tpt = tpt;
    [cb->records addObject:d];
}
- (void)dispatchThreadgroups:(MTLSize)tg threadsPerThreadgroup:(MTLSize)tpt {
    [self record:tg grid:MTLSizeMake(tg.width * tpt.width, tg.height * tpt.height, tg.depth * tpt.depth) threads:tpt];
}
- (void)dispatchThreads:(MTLSize)threads threadsPerThreadgroup:(MTLSize)tpt {
    NSUInteger w = tpt.width ? tpt.width : 1, h = tpt.height ? tpt.height : 1, dd = tpt.depth ? tpt.depth : 1;
    MTLSize g = {(threads.width + w - 1) / w, (threads.height + h - 1) / h, (threads.depth + dd - 1) / dd};
    [self record:g grid:threads threads:tpt];
}
- (void)endEncoding { ended = YES; }
- (void)memoryBarrierWithScope:(MTLBarrierScope)scope {}
- (void)memoryBarrierWithResources:(const id<MTLResource> __unsafe_unretained [])resources count:(NSUInteger)count {}
- (void)insertDebugSignpost:(NSString *)string {}
- (void)pushDebugGroup:(NSString *)string {}
- (void)popDebugGroup {}
@end


// ---------------------------------------------------------------------------------------------------------------------------------------- blit encoder
// Copies and fills are done on the CPU at commit, in order with the passes and dispatches: buffers are host memory and a texture's host copy is current after every pass (the
// render and compute paths copy what the GPU wrote back into it), so a blit between them is a memcpy and the destination texture is marked as written by the host (it is uploaded
// before its next use on the GPU). Textures are 2D with one level, so slices and levels other than 0 are errors.
@interface RNBlit : NSObject {
@public
    int kind;                                        // 0 buffer to texture, 1 texture to buffer, 2 texture to texture, 3 buffer to buffer, 4 fill, 5 generate mipmaps (dt)
    NSUInteger slevel, dlevel;                       // mipmap levels of the source and destination textures
    RedNaviMTLBuffer *sb, *db;
    RedNaviMTLTexture *st, *dt;
    NSUInteger soff, doff, sbpr, dbpr, size;
    MTLOrigin so, dorg;
    MTLSize sz;
    uint8_t value;
}
@end
@implementation RNBlit
@end

static rn_vk_image *rn_scanout_image(rn_vk *vk, uint32_t surfId, size_t w, size_t h);
static rn_vk_image *rn_display_vram_get(rn_vk *vk, RedNaviMTLTexture *rt, BOOL create);
// A texture whose pixels are only its own image (and the host copy of it): not over a buffer or caller memory, not a view, not a surface or a depth texture.
// A surface texture whose pixels live in its image on the card and are copied to and from the surface around the command buffer (rn_shadow_load, rn_shadow_store): the card can copy between
// such images like between plain ones, the copy back to the surface is made at the end of the command buffer. Only outside WindowServer (rn_zc_gpucopy).
static inline BOOL rn_card_surface_image(RedNaviMTLTexture *t) { return t && t->img && !t->parent && !t->srcBuf && !t->srcRaw && !t->dep && !t->displayScan && t->surf && (t->shadow || t->hbuf); }
static BOOL rn_plain_image(RedNaviMTLTexture *t) { return t && t->img && !t->parent && !t->srcBuf && !t->srcRaw && !t->surf && !t->dep && !t->displayScan; }
static NSString *rn_run_blit(RNBlit *b) {
    // The work before a blit is only recorded in the open batch. A copy the card can do is recorded after it (rn_vk_batch_*); one made on the host runs now, so the batch runs first (rn_vk_batch_sync).
    rn_vk *bvk = rn_vk_shared();
    if ((b->st && !b->st->img) || (b->dt && !b->dt->img)) {   // a depth or stencil texture (rn_vk_depth, no host copy, not copied by these paths): skipped rather than read through a NULL image
        static atomic_int said; if (atomic_fetch_add(&said, 1) < 8) rn_log("blit kind %d with a depth or stencil texture skipped (source pf %lu, destination pf %lu)", b->kind, b->st ? (unsigned long)b->st->pf : 0ul, b->dt ? (unsigned long)b->dt->pf : 0ul);
        return nil;
    }
    switch (b->kind) {
    case 0: case 1: {
        RedNaviMTLTexture *t = b->kind == 0 ? b->dt : b->st;
        RedNaviMTLBuffer *bf = b->kind == 0 ? b->sb : b->db;
        const MTLOrigin o = b->kind == 0 ? b->dorg : b->so;
        const NSUInteger bpr = b->kind == 0 ? b->sbpr : b->dbpr, off = b->kind == 0 ? b->soff : b->doff, lv = b->kind == 0 ? b->dlevel : b->slevel;
        if (!t || !bf) {
            static int said; if (said < 40) { said++; rn_log("blit kind %d failed: texture %p (alen %lu, %lux%lu fmt %lu type %ld), buffer %p, region %lux%lu at (%lu,%lu), bpr %lu", b->kind, (__bridge void *)t, t ? (unsigned long)t->alen : 0ul, t ? (unsigned long)t->w : 0ul, t ? (unsigned long)t->h : 0ul, t ? (unsigned long)t->pf : 0ul, t ? (long)t->ttype : -1l, (__bridge void *)bf, (unsigned long)b->sz.width, (unsigned long)b->sz.height, (unsigned long)o.x, (unsigned long)o.y, (unsigned long)bpr); }
            return @"blit: a texture or buffer is missing";
        }
        if (rn_diag && getenv("RN_LOG_ARRAYS") && t->ttype == MTLTextureType2DArray && rn_bufp(bf->b, 0)) rn_log("blit kind %d: 2D array %lux%lux%lu, region %lux%lux%lu at (%lu,%lu,%lu), buffer %p offset %lu bpr %lu, first bytes %08x", b->kind, (unsigned long)t->w, (unsigned long)t->h, (unsigned long)t->d, (unsigned long)b->sz.width, (unsigned long)b->sz.height, (unsigned long)b->sz.depth, (unsigned long)o.x, (unsigned long)o.y, (unsigned long)o.z, (__bridge void *)bf, (unsigned long)off, (unsigned long)bpr, *(const uint32_t *)((const uint8_t *)rn_vk_buffer_contents(bf->b) + off + 6 * bpr + 8));
        if (lv >= (t->levels_ ? t->levels_ : 1)) return @"blit: the mipmap level is not in the texture";
        if (o.z || b->sz.depth > 1 || o.x + b->sz.width > rn_lvl(t->w, lv) || o.y + b->sz.height > (lv ? rn_lvl(t->h, lv) * (RN_LAYERED(t->ttype) ? t->d : 1) : rn_tex_rows(t))) return @"blit: the region is outside the texture";
        if (!b->sz.width || !b->sz.height) return nil;
        if (bpr < b->sz.width * t->texel) return @"blit: bytesPerRow is smaller than a row of the region";
        if (off + (b->sz.height - 1) * bpr + b->sz.width * t->texel > bf->len) return @"blit: the region is outside the buffer";
        rn_vk_image *card = b->kind == 1 && !lv ? rn_display_vram_peek((__bridge void *)t) : NULL;      // reading a scanout surface: its pixels are in the card's copy
        size_t tpitch;
        if (!card && !lv && !o.z && b->sz.depth <= 1 && rn_plain_image(t) &&
            !rn_vk_batch_image_buffer(bvk, t->img, bf->b, off, bpr, (uint32_t)o.x, (uint32_t)o.y, (uint32_t)b->sz.width, (uint32_t)b->sz.height, b->kind == 0)) {
            return nil;
        }
        if (bvk) rn_vk_batch_sync(bvk);
        // A buffer in VRAM the CPU cannot map (Private), or reads too slowly (a Shared one): the rows go through a host buffer, copied from it on the card before (to a texture) or into it after (from a texture).
        const size_t span = (b->sz.height - 1) * bpr + b->sz.width * t->texel;
        rn_vk_buffer *stage = NULL;
        uint8_t *buf = b->kind == 0 && rn_vk_buffer_slow_read(bf->b, span) ? NULL : (uint8_t *)rn_vk_buffer_contents(bf->b);
        if (buf) buf += off;
        else {
            rn_vk *svk = rn_vk_shared();
            if (!svk || !(stage = rn_vk_buffer_create(svk, span))) return @"blit: no host memory to stage a copy with a Private buffer";
            // into a buffer too when its rows have gaps: the whole span is written back below, and the gaps must keep their bytes
            if ((b->kind == 0 || bpr != b->sz.width * t->texel) && rn_vk_buffer_copy(svk, bf->b, off, stage, 0, span)) { rn_vk_buffer_destroy(svk, stage); return @"blit: reading the Private buffer on the card failed"; }
            buf = (uint8_t *)rn_vk_buffer_contents(stage);
        }
        uint8_t *tex = rn_level_host(t, card ? card : t->img, lv, &tpitch);
        for (NSUInteger y = 0; y < b->sz.height; y++) {
            uint8_t *tp = tex + (o.y + y) * tpitch + o.x * t->texel, *bp = buf + y * bpr;
            if (b->kind == 0) memcpy(tp, bp, b->sz.width * t->texel); else memcpy(bp, tp, b->sz.width * t->texel);
        }
        if (stage) {
            rn_vk *svk = rn_vk_shared();
            const int rc = b->kind == 1 ? rn_vk_buffer_copy(svk, stage, 0, bf->b, off, span) : 0;
            rn_vk_buffer_destroy(svk, stage);
            if (rc) return @"blit: writing the Private buffer on the card failed";
        }
        if (b->kind == 0) { rn_vk_image_host_wrote(t->img); rn_display_host_write_note((__bridge void *)t, "a blit from a buffer"); }
        return nil;
    }
    case 2: {
        RedNaviMTLTexture *s2 = b->st, *d2 = b->dt;
        if (!s2 || !d2) return @"blit: a texture is missing";
        if (s2->texel != d2->texel) return @"blit: the textures have different texel sizes";
        if (b->slevel || b->dlevel) {        // between mipmap levels: on the host copies
            if (b->slevel >= (s2->levels_ ? s2->levels_ : 1) || b->dlevel >= (d2->levels_ ? d2->levels_ : 1)) return @"blit: a mipmap level is not in the texture";
            const NSUInteger srows = rn_lvl(s2->h, b->slevel) * (RN_LAYERED(s2->ttype) ? s2->d : 1), drows = rn_lvl(d2->h, b->dlevel) * (RN_LAYERED(d2->ttype) ? d2->d : 1);
            if (b->so.z || b->dorg.z || b->sz.depth > 1 || b->so.x + b->sz.width > rn_lvl(s2->w, b->slevel) || b->so.y + b->sz.height > srows || b->dorg.x + b->sz.width > rn_lvl(d2->w, b->dlevel) || b->dorg.y + b->sz.height > drows)
                return @"blit: the region is outside a texture level";
            size_t spitch, dpitch;
            const uint8_t *sp = rn_level_host(s2, s2->img, b->slevel, &spitch);
            uint8_t *dp = rn_level_host(d2, d2->img, b->dlevel, &dpitch);
            for (NSUInteger y = 0; y < b->sz.height; y++) memmove(dp + (b->dorg.y + y) * dpitch + b->dorg.x * d2->texel, sp + (b->so.y + y) * spitch + b->so.x * s2->texel, b->sz.width * s2->texel);
            rn_vk_image_host_wrote(d2->img);
            return nil;
        }
        if (b->so.z || b->dorg.z || b->sz.depth > 1 || b->so.x + b->sz.width > s2->w || b->so.y + b->sz.height > rn_tex_rows(s2) || b->dorg.x + b->sz.width > d2->w || b->dorg.y + b->sz.height > rn_tex_rows(d2))
            return @"blit: the region is outside a texture";
        {   // Keep all 2D texture-to-texture blits (plain, cardcopy, zeroCopy IOSurface, displayScan, client-storage srcRaw/srcBuf, and views) on the GPU inside the open batch.
            RedNaviMTLTexture *sr = s2->parent ? s2->parent : s2, *dr = d2->parent ? d2->parent : d2;
            if (bvk && !sr->dep && !dr->dep && !dr->srcBuf && !dr->srcRaw) {
                const BOOL sDirect = sr->displayScan && sr->surf && rn_scanout_image(bvk, (uint32_t)IOSurfaceGetID(sr->surf), sr->w, sr->h) != NULL;
                const BOOL dDirect = dr->displayScan && dr->surf && rn_scanout_image(bvk, (uint32_t)IOSurfaceGetID(dr->surf), dr->w, dr->h) != NULL;
                rn_vk_image *spv = rn_display_vram_peek((__bridge void *)s2);
                rn_vk_image *si = sDirect ? rn_display_vram_get(bvk, sr, YES) : (spv ? spv : s2->img);
                rn_vk_image *di = dDirect ? rn_display_vram_get(bvk, dr, YES) : d2->img;
                if (si && di) {
                    if (!rn_vk_batch_image_region(bvk, si, di, (uint32_t)b->so.x, (uint32_t)b->so.y, (uint32_t)b->dorg.x, (uint32_t)b->dorg.y, (uint32_t)b->sz.width, (uint32_t)b->sz.height)) return nil;
                    if ((sDirect || dDirect) && !rn_vk_image_copy_region(bvk, si, di, (uint32_t)b->so.x, (uint32_t)b->so.y, (uint32_t)b->dorg.x, (uint32_t)b->dorg.y, (uint32_t)b->sz.width, (uint32_t)b->sz.height)) return nil;
                }
            }
        }
        rn_vk_image *scard = rn_display_vram_peek((__bridge void *)s2);
        const uint8_t *sp = rn_vk_image_staging(scard ? scard : s2->img);
        const BOOL fullDst = b->dorg.x == 0 && b->dorg.y == 0 && b->sz.width == d2->w && b->sz.height == rn_tex_rows(d2);
        uint8_t *dp = fullDst ? rn_vk_image_staging_overwrite(d2->img, NULL) : rn_vk_image_staging(d2->img);
        const size_t spitch = rn_vk_image_row_bytes(scard ? scard : s2->img), dpitch = rn_vk_image_row_bytes(d2->img);     // a zero-copy IOSurface image has the surface's row pitch
        for (NSUInteger y = 0; y < b->sz.height; y++) memmove(dp + (b->dorg.y + y) * dpitch + b->dorg.x * d2->texel, sp + (b->so.y + y) * spitch + b->so.x * s2->texel, b->sz.width * s2->texel);
        rn_vk_image_host_wrote(d2->img);
        rn_display_host_write_note((__bridge void *)d2, "a blit on the host");
        return nil;
    }
    case 5: {
        rn_vk *gvk = rn_vk_shared();
        if (!b->dt || !b->dt->img || !gvk) return @"generateMipmaps: not a texture with an image";
        return rn_vk_image_gen_mips(gvk, b->dt->img) ? @"generateMipmaps failed on the card" : nil;
    }
    case 3:
        if (!b->sb || !b->db || b->soff + b->size > b->sb->len || b->doff + b->size > b->db->len) return @"blit: a buffer range is outside its buffer";
        if (!rn_vk_batch_buffer_copy(bvk, b->sb->b, b->soff, b->db->b, b->doff, b->size)) return nil;
        if (bvk) rn_vk_batch_sync(bvk);
        {
            uint8_t *dp = (uint8_t *)rn_vk_buffer_contents(b->db->b), *sp = (uint8_t *)rn_vk_buffer_contents(b->sb->b);
            if (dp && sp) { memmove(dp + b->doff, sp + b->soff, b->size); return nil; }
            // a Private buffer on either side: the copy is made on the card (overlapping ranges of one buffer through a host buffer, vkCmdCopyBuffer does not allow them)
            rn_vk *cvk = rn_vk_shared();
            if (!cvk) return @"blit: no device";
            if (b->sb->b == b->db->b && b->soff < b->doff + b->size && b->doff < b->soff + b->size) {
                rn_vk_buffer *t = rn_vk_buffer_create(cvk, b->size);
                if (!t) return @"blit: no host memory to stage an overlapping copy";
                const int rc = rn_vk_buffer_copy(cvk, b->sb->b, b->soff, t, 0, b->size) || rn_vk_buffer_copy(cvk, t, 0, b->db->b, b->doff, b->size);
                rn_vk_buffer_destroy(cvk, t);
                return rc ? @"blit: the copy on the card failed" : nil;
            }
            return rn_vk_buffer_copy(cvk, b->sb->b, b->soff, b->db->b, b->doff, b->size) ? @"blit: the copy on the card failed" : nil;
        }
    case 4:
        if (!b->db || b->doff + b->size > b->db->len) return @"fillBuffer: the range is outside the buffer";
        if (!rn_vk_batch_buffer_fill(bvk, b->db->b, b->doff, b->size, (uint32_t)(uint8_t)b->value * 0x01010101u)) return nil;
        if (bvk) rn_vk_batch_sync(bvk);
        {
            uint8_t *dp = (uint8_t *)rn_vk_buffer_contents(b->db->b);
            if (dp) { memset(dp + b->doff, b->value, b->size); return nil; }
            rn_vk *fvk = rn_vk_shared();
            if (!fvk) return @"fillBuffer: no device";
            const uint32_t pat = (uint32_t)(uint8_t)b->value * 0x01010101u;
            if (!((b->doff | b->size) & 3)) return rn_vk_buffer_fill(fvk, b->db->b, b->doff, b->size, pat) ? @"fillBuffer: the fill on the card failed" : nil;
            rn_vk_buffer *t = rn_vk_buffer_create(fvk, b->size);         // a range that is not a multiple of 4 bytes: filled in host memory and copied
            if (!t) return @"fillBuffer: no host memory to stage the fill";
            memset(rn_vk_buffer_contents(t), b->value, b->size);
            const int rc = rn_vk_buffer_copy(fvk, t, 0, b->db->b, b->doff, b->size);
            rn_vk_buffer_destroy(fvk, t);
            return rc ? @"fillBuffer: the copy on the card failed" : nil;
        }
    }
    return @"blit: unknown operation";
}

@interface RedNaviMTLBlitCommandEncoder : NSObject {
    RedNaviMTLCommandBuffer *cb;
    NSString *label_;
    BOOL ended;
}
- (instancetype)initWithCommandBuffer:(RedNaviMTLCommandBuffer *)c;
@end
@implementation RedNaviMTLBlitCommandEncoder
+ (void)load { class_addProtocol(self, @protocol(MTLBlitCommandEncoder)); class_addProtocol(self, @protocol(MTLCommandEncoder)); }
- (instancetype)initWithCommandBuffer:(RedNaviMTLCommandBuffer *)c { if ((self = [super init])) cb = c; return self; }
- (id<MTLDevice>)device { return cb->dev; }
- (NSString *)label { return label_; }
- (void)setLabel:(NSString *)l { label_ = [l copy]; }
- (RNBlit *)add:(int)kind {
    RNBlit *b = [RNBlit new];
    b->kind = kind;
    [cb->records addObject:b];
    return b;
}
- (void)copyFromBuffer:(id<MTLBuffer>)buf sourceOffset:(NSUInteger)so sourceBytesPerRow:(NSUInteger)bpr sourceBytesPerImage:(NSUInteger)bpi sourceSize:(MTLSize)size toTexture:(id<MTLTexture>)tex
      destinationSlice:(NSUInteger)slice destinationLevel:(NSUInteger)level destinationOrigin:(MTLOrigin)origin {
    RNBlit *b = [self add:0];
    b->sb = (RedNaviMTLBuffer *)buf; b->soff = so; b->sbpr = bpr; b->dt = (RedNaviMTLTexture *)tex; b->dorg = origin; b->sz = size;
    b->dlevel = level;
    if (slice) { if (!rn_slice_rows_l(b->dt, slice, level, &b->dorg)) b->dt = nil; }   // a slice of a 1D array is a row of the image, one of a 2D array h rows (of the level)
}
- (void)copyFromBuffer:(id<MTLBuffer>)buf sourceOffset:(NSUInteger)so sourceBytesPerRow:(NSUInteger)bpr sourceBytesPerImage:(NSUInteger)bpi sourceSize:(MTLSize)size toTexture:(id<MTLTexture>)tex
      destinationSlice:(NSUInteger)slice destinationLevel:(NSUInteger)level destinationOrigin:(MTLOrigin)origin options:(MTLBlitOption)options {
    [self copyFromBuffer:buf sourceOffset:so sourceBytesPerRow:bpr sourceBytesPerImage:bpi sourceSize:size toTexture:tex destinationSlice:slice destinationLevel:level destinationOrigin:origin];
}
- (void)copyFromTexture:(id<MTLTexture>)tex sourceSlice:(NSUInteger)slice sourceLevel:(NSUInteger)level sourceOrigin:(MTLOrigin)origin sourceSize:(MTLSize)size toBuffer:(id<MTLBuffer>)buf
      destinationOffset:(NSUInteger)doff destinationBytesPerRow:(NSUInteger)bpr destinationBytesPerImage:(NSUInteger)bpi {
    RNBlit *b = [self add:1];
    b->st = (RedNaviMTLTexture *)tex; b->so = origin; b->sz = size; b->db = (RedNaviMTLBuffer *)buf; b->doff = doff; b->dbpr = bpr;
    b->slevel = level;
    if (slice) { if (!rn_slice_rows_l(b->st, slice, level, &b->so)) b->st = nil; }
}
- (void)copyFromTexture:(id<MTLTexture>)tex sourceSlice:(NSUInteger)slice sourceLevel:(NSUInteger)level sourceOrigin:(MTLOrigin)origin sourceSize:(MTLSize)size toBuffer:(id<MTLBuffer>)buf
      destinationOffset:(NSUInteger)doff destinationBytesPerRow:(NSUInteger)bpr destinationBytesPerImage:(NSUInteger)bpi options:(MTLBlitOption)options {
    [self copyFromTexture:tex sourceSlice:slice sourceLevel:level sourceOrigin:origin sourceSize:size toBuffer:buf destinationOffset:doff destinationBytesPerRow:bpr destinationBytesPerImage:bpi];
}
- (void)copyFromTexture:(id<MTLTexture>)src sourceSlice:(NSUInteger)ss sourceLevel:(NSUInteger)sl sourceOrigin:(MTLOrigin)so sourceSize:(MTLSize)size toTexture:(id<MTLTexture>)dst
       destinationSlice:(NSUInteger)ds destinationLevel:(NSUInteger)dl destinationOrigin:(MTLOrigin)dorg {
    RNBlit *b = [self add:2];
    b->st = (RedNaviMTLTexture *)src; b->so = so; b->sz = size; b->dt = (RedNaviMTLTexture *)dst; b->dorg = dorg;
    b->slevel = sl; b->dlevel = dl;
    if (ss && !rn_slice_rows_l(b->st, ss, sl, &b->so)) b->dt = nil;
    if (ds && !rn_slice_rows_l(b->dt, ds, dl, &b->dorg)) b->dt = nil;
}
- (void)copyFromTexture:(id<MTLTexture>)src toTexture:(id<MTLTexture>)dst {
    [self copyFromTexture:src sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(src.width, src.height, 1) toTexture:dst destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
}
- (void)copyFromTexture:(id<MTLTexture>)src sourceSlice:(NSUInteger)ss sourceLevel:(NSUInteger)sl toTexture:(id<MTLTexture>)dst destinationSlice:(NSUInteger)ds destinationLevel:(NSUInteger)dl sliceCount:(NSUInteger)n levelCount:(NSUInteger)lc {
    if (!n || !lc) return;
    for (NSUInteger l = 0; l < lc; l++)
        for (NSUInteger i = 0; i < n; i++) {
            const NSUInteger lw = rn_lvl(src.width, sl + l), lh = rn_lvl(src.height, sl + l);
            [self copyFromTexture:src sourceSlice:ss + i sourceLevel:sl + l sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(lw, lh, 1) toTexture:dst destinationSlice:ds + i destinationLevel:dl + l destinationOrigin:MTLOriginMake(0, 0, 0)];
        }
}
- (void)copyFromBuffer:(id<MTLBuffer>)src sourceOffset:(NSUInteger)so toBuffer:(id<MTLBuffer>)dst destinationOffset:(NSUInteger)doff size:(NSUInteger)size {
    RNBlit *b = [self add:3];
    b->sb = (RedNaviMTLBuffer *)src; b->soff = so; b->db = (RedNaviMTLBuffer *)dst; b->doff = doff; b->size = size;
}
- (void)fillBuffer:(id<MTLBuffer>)buf range:(NSRange)range value:(uint8_t)value {
    RNBlit *b = [self add:4];
    b->db = (RedNaviMTLBuffer *)buf; b->doff = range.location; b->size = range.length; b->value = value;
}
// on the card, in order with the passes of the command buffer (rn_vk_image_gen_mips); a texture with one level has nothing to do
- (void)generateMipmapsForTexture:(id<MTLTexture>)texture {
    if (![texture isKindOfClass:[RedNaviMTLTexture class]] || texture.mipmapLevelCount < 2) return;
    RNBlit *b = [self add:5];
    b->dt = (RedNaviMTLTexture *)texture;
}
- (void)synchronizeResource:(id<MTLResource>)resource {      // a Managed buffer in VRAM: its CPU copy is read back when the work before this has run, before the command buffer completes
    RedNaviMTLBuffer *x = nil;
    if ([(id)resource isKindOfClass:[RedNaviMTLBuffer class]]) x = (RedNaviMTLBuffer *)resource;
    else if ([(id)resource isKindOfClass:[RedNaviMTLTexture class]]) { RedNaviMTLTexture *t = (RedNaviMTLTexture *)resource; x = (t->parent ? t->parent : t)->srcBuf; }   // a texture over a buffer: its bytes are the buffer's
    if (x && x->managedDev_) [self add:6]->db = x;
}
- (void)synchronizeTexture:(id<MTLTexture>)texture slice:(NSUInteger)slice level:(NSUInteger)level { [self synchronizeResource:texture]; }
- (void)optimizeContentsForGPUAccess:(id<MTLTexture>)texture {}
- (void)optimizeContentsForGPUAccess:(id<MTLTexture>)texture slice:(NSUInteger)slice level:(NSUInteger)level {}
- (void)optimizeContentsForCPUAccess:(id<MTLTexture>)texture {}
- (void)optimizeContentsForCPUAccess:(id<MTLTexture>)texture slice:(NSUInteger)slice level:(NSUInteger)level {}
- (void)updateFence:(id<MTLFence>)fence {}
- (void)waitForFence:(id<MTLFence>)fence {}
- (void)endEncoding { ended = YES; }
- (void)insertDebugSignpost:(NSString *)string {}
- (void)pushDebugGroup:(NSString *)string {}
- (void)popDebugGroup {}
@end


@interface RedNaviMTLRenderCommandEncoder : NSObject {
    RedNaviMTLCommandBuffer *cb;
    RNRenderPass *pass;
    RedNaviMTLRenderPipelineState *pso;
    RedNaviMTLBuffer *bufs[2][RN_MTL_SLOTS];
    uint64_t offs[2][RN_MTL_SLOTS];
    NSData *bytesAt[2][RN_MTL_SLOTS];
    RedNaviMTLTexture *texs[2][RN_MTL_SLOTS];
    RedNaviMTLSamplerState *samps[2][RN_MTL_SLOTS];
    BOOL hasViewport, hasScissor, hasBlendColor;
    float blendColor[4];
    double viewport[6];
    uint32_t scissor[4];
    RedNaviMTLDepthStencilState *dss;                // the depth stencil state set, if any
    uint32_t stencilRef[2];                          // front and back reference values
    unsigned cullMode;                               // MTLCullMode, default none
    BOOL counterClockwise;                           // MTLWinding, default clockwise
    NSString *label_;
    BOOL ended;
}
- (instancetype)initWithCommandBuffer:(RedNaviMTLCommandBuffer *)c pass:(RNRenderPass *)p;
@end
@implementation RedNaviMTLRenderCommandEncoder
+ (void)load { class_addProtocol(self, @protocol(MTLRenderCommandEncoder)); class_addProtocol(self, @protocol(MTLCommandEncoder)); }
- (instancetype)initWithCommandBuffer:(RedNaviMTLCommandBuffer *)c pass:(RNRenderPass *)p { if ((self = [super init])) { cb = c; pass = p; } return self; }
- (id<MTLDevice>)device { return cb->dev; }
- (NSString *)label { return label_; }
- (void)setLabel:(NSString *)l { label_ = [l copy]; }
- (void)setRenderPipelineState:(id<MTLRenderPipelineState>)state { pso = (RedNaviMTLRenderPipelineState *)state; }
- (void)bindBuffer:(id<MTLBuffer>)b offset:(NSUInteger)o index:(NSUInteger)i stage:(int)st { if ((rn_diag && getenv("RN_LOG_BUFFERS"))) rn_log("trace: set%sBuffer %p off %lu idx %lu", st ? "Fragment" : "Vertex", b, (unsigned long)o, (unsigned long)i); if (rn_slot_ok(i, "buffer")) { bufs[st][i] = (RedNaviMTLBuffer *)b; offs[st][i] = o; bytesAt[st][i] = nil; } }
- (void)bindBytes:(const void *)bytes length:(NSUInteger)len index:(NSUInteger)i stage:(int)st { if (rn_slot_ok(i, "buffer")) { bytesAt[st][i] = [NSData dataWithBytes:bytes length:len]; bufs[st][i] = nil; } }
- (void)setVertexBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index { [self bindBuffer:buffer offset:offset index:index stage:0]; }
- (void)setVertexBuffers:(const id<MTLBuffer> __unsafe_unretained [])buffers offsets:(const NSUInteger [])offsets withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; i++) [self bindBuffer:buffers[i] offset:offsets[i] index:range.location + i stage:0];
}
- (void)setVertexBufferOffset:(NSUInteger)offset atIndex:(NSUInteger)index { if ((rn_diag && getenv("RN_LOG_BUFFERS"))) rn_log("trace: setVertexBufferOffset off %lu idx %lu", (unsigned long)offset, (unsigned long)index); if (index < RN_MTL_SLOTS) offs[0][index] = offset; }
- (void)setVertexBytes:(const void *)bytes length:(NSUInteger)length atIndex:(NSUInteger)index { [self bindBytes:bytes length:length index:index stage:0]; }
- (void)setFragmentBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index { [self bindBuffer:buffer offset:offset index:index stage:1]; }
- (void)setFragmentBuffers:(const id<MTLBuffer> __unsafe_unretained [])buffers offsets:(const NSUInteger [])offsets withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; i++) [self bindBuffer:buffers[i] offset:offsets[i] index:range.location + i stage:1];
}
- (void)setFragmentBufferOffset:(NSUInteger)offset atIndex:(NSUInteger)index { if ((rn_diag && getenv("RN_LOG_BUFFERS"))) rn_log("trace: setFragmentBufferOffset off %lu idx %lu", (unsigned long)offset, (unsigned long)index); if (index < RN_MTL_SLOTS) offs[1][index] = offset; }
- (void)setFragmentBytes:(const void *)bytes length:(NSUInteger)length atIndex:(NSUInteger)index { [self bindBytes:bytes length:length index:index stage:1]; }
- (void)setVertexTexture:(id<MTLTexture>)t atIndex:(NSUInteger)i { if (rn_diag && getenv("RN_LOG_BUFFERS")) rn_log("trace: setVertexTexture %p (%s) idx %lu", t, t ? class_getName(object_getClass(t)) : "-", (unsigned long)i); if (rn_slot_ok(i, "texture")) texs[0][i] = (RedNaviMTLTexture *)t; }
- (void)setFragmentTexture:(id<MTLTexture>)t atIndex:(NSUInteger)i { if (rn_diag && getenv("RN_LOG_BUFFERS")) rn_log("trace: setFragmentTexture %p (%s) idx %lu", t, t ? class_getName(object_getClass(t)) : "-", (unsigned long)i); if (rn_slot_ok(i, "texture")) texs[1][i] = (RedNaviMTLTexture *)t; }
- (void)setVertexTextures:(const id<MTLTexture> __unsafe_unretained [])t withRange:(NSRange)r { for (NSUInteger i = 0; i < r.length; i++) [self setVertexTexture:t[i] atIndex:r.location + i]; }
- (void)setFragmentTextures:(const id<MTLTexture> __unsafe_unretained [])t withRange:(NSRange)r { for (NSUInteger i = 0; i < r.length; i++) [self setFragmentTexture:t[i] atIndex:r.location + i]; }
- (void)setVertexSamplerState:(id<MTLSamplerState>)s atIndex:(NSUInteger)i { if (rn_slot_ok(i, "sampler")) samps[0][i] = (RedNaviMTLSamplerState *)s; }
- (void)setFragmentSamplerState:(id<MTLSamplerState>)s atIndex:(NSUInteger)i { if (rn_slot_ok(i, "sampler")) samps[1][i] = (RedNaviMTLSamplerState *)s; }
- (void)setVertexSamplerStates:(const id<MTLSamplerState> __unsafe_unretained [])s withRange:(NSRange)r { for (NSUInteger i = 0; i < r.length; i++) [self setVertexSamplerState:s[i] atIndex:r.location + i]; }
- (void)setFragmentSamplerStates:(const id<MTLSamplerState> __unsafe_unretained [])s withRange:(NSRange)r { for (NSUInteger i = 0; i < r.length; i++) [self setFragmentSamplerState:s[i] atIndex:r.location + i]; }
// The LOD clamps of the encoder (OpenGL's GL_TEXTURE_MIN_LOD/MAX_LOD) are not applied: the sampler's own clamps are used.
- (void)setVertexSamplerState:(id<MTLSamplerState>)s lodMinClamp:(float)lo lodMaxClamp:(float)hi atIndex:(NSUInteger)i { [self setVertexSamplerState:s atIndex:i]; }
- (void)setFragmentSamplerState:(id<MTLSamplerState>)s lodMinClamp:(float)lo lodMaxClamp:(float)hi atIndex:(NSUInteger)i { [self setFragmentSamplerState:s atIndex:i]; }
- (void)setViewport:(MTLViewport)v {
    hasViewport = YES;
    viewport[0] = v.originX; viewport[1] = v.originY; viewport[2] = v.width; viewport[3] = v.height; viewport[4] = v.znear; viewport[5] = v.zfar;
}
- (void)setColorStoreAction:(MTLStoreAction)action atIndex:(NSUInteger)idx { if (pass && idx < 8) pass->store[idx] = (action != MTLStoreActionDontCare); }
- (void)setColorStoreActionOptions:(MTLStoreActionOptions)options atIndex:(NSUInteger)idx { (void)options; (void)idx; }
- (void)setDepthStoreAction:(MTLStoreAction)action { (void)action; }
- (void)setDepthStoreActionOptions:(MTLStoreActionOptions)options { (void)options; }
- (void)setStencilStoreAction:(MTLStoreAction)action { (void)action; }
- (void)setStencilStoreActionOptions:(MTLStoreActionOptions)options { (void)options; }
- (void)setScissorRect:(MTLScissorRect)r { hasScissor = YES; scissor[0] = (uint32_t)r.x; scissor[1] = (uint32_t)r.y; scissor[2] = (uint32_t)r.width; scissor[3] = (uint32_t)r.height; }
// The arrayed forms: one viewport and one scissor are kept (no viewport index in the shaders), so the first of each is used, as setViewport: / setScissorRect: would set it.
- (void)setViewports:(const MTLViewport [])v count:(NSUInteger)n { if (n) [self setViewport:v[0]]; if (n > 1) [self ignored:"viewports beyond the first"]; }
- (void)setScissorRects:(const MTLScissorRect [])r count:(NSUInteger)n { if (n) [self setScissorRect:r[0]]; if (n > 1) [self ignored:"scissor rects beyond the first"]; }
// state that is not implemented yet is logged once and ignored: there is no depth test
- (void)ignored:(const char *)what { if (!rn_diag) return; static NSMutableSet *seen; if (!seen) seen = [NSMutableSet new]; NSString *k = @(what); if (![seen containsObject:k]) { [seen addObject:k]; rn_log("render encoder: %s is not implemented, ignored", what); } }
- (void)setDepthClipMode:(MTLDepthClipMode)m { if (m != MTLDepthClipModeClip) [self ignored:"depth clip mode (clamp)"]; }
- (void)setVisibilityResultMode:(MTLVisibilityResultMode)m offset:(NSUInteger)o { if (m != MTLVisibilityResultModeDisabled) [self ignored:"visibility result mode (occlusion queries)"]; }
- (void)textureBarrier { [self ignored:"textureBarrier"]; }
- (void)setCullMode:(MTLCullMode)m { cullMode = (unsigned)m; }
- (void)setFrontFacingWinding:(MTLWinding)w { counterClockwise = w == MTLWindingCounterClockwise; }
- (void)setTriangleFillMode:(MTLTriangleFillMode)m { if (m != MTLTriangleFillModeFill) [self ignored:"triangle fill mode"]; }
- (void)setDepthStencilState:(id<MTLDepthStencilState>)s { dss = (RedNaviMTLDepthStencilState *)s; }
- (void)setDepthBias:(float)d slopeScale:(float)s clamp:(float)c {}
- (void)setBlendColorRed:(float)r green:(float)g blue:(float)b alpha:(float)a { hasBlendColor = YES; blendColor[0] = r; blendColor[1] = g; blendColor[2] = b; blendColor[3] = a; }
- (void)setStencilReferenceValue:(uint32_t)v { stencilRef[0] = stencilRef[1] = v; }
- (void)setStencilFrontReferenceValue:(uint32_t)f backReferenceValue:(uint32_t)b { stencilRef[0] = f; stencilRef[1] = b; }
- (void)drawPrimitives:(MTLPrimitiveType)type vertexStart:(NSUInteger)start vertexCount:(NSUInteger)count instanceCount:(NSUInteger)instances baseInstance:(NSUInteger)base {
    if (!pso) { rn_log("draw without a render pipeline state"); return; }
    if (pso->discard) return;
    RNDraw *d = [RNDraw new];
    d->pso = pso;
    for (int s = 0; s < 2; s++) for (int i = 0; i < RN_MTL_SLOTS; i++) {
        d->offs[s][i] = offs[s][i];
        __unsafe_unretained RedNaviMTLBuffer *b = bufs[s][i]; if (b) d->bufs[s][i] = (__bridge RedNaviMTLBuffer *)CFRetain((__bridge CFTypeRef)b);
        __unsafe_unretained NSData *y = bytesAt[s][i]; if (y) d->bytesAt[s][i] = (__bridge NSData *)CFRetain((__bridge CFTypeRef)y);
        __unsafe_unretained RedNaviMTLTexture *t = texs[s][i]; if (t) d->texs[s][i] = (__bridge RedNaviMTLTexture *)CFRetain((__bridge CFTypeRef)t);
        __unsafe_unretained RedNaviMTLSamplerState *m = samps[s][i]; if (m) d->samps[s][i] = (__bridge RedNaviMTLSamplerState *)CFRetain((__bridge CFTypeRef)m);
    }
    d->hasViewport = hasViewport; memcpy(d->viewport, viewport, sizeof(viewport));
    d->hasScissor = hasScissor; memcpy(d->scissor, scissor, sizeof(scissor));
    d->hasBlendColor = hasBlendColor; memcpy(d->blendColor, blendColor, sizeof(blendColor));
    d->prim = (unsigned)type; d->vertexStart = (unsigned)start; d->vertexCount = (unsigned)count; d->instanceCount = (unsigned)instances; d->baseInstance = (unsigned)base;
    d->cull = cullMode; d->clockwise = !counterClockwise;
    if (dss) { d->ds = dss->ds; d->ds.front.ref = stencilRef[0]; d->ds.back.ref = stencilRef[1]; }
    if ((rn_diag && getenv("RN_LOG_BUFFERS"))) {                                 // does anything rewrite the vertex data of the earlier draws while the rest is encoded?
        static NSMutableArray *snaps; if (!snaps) snaps = [NSMutableArray new];
        static unsigned drawNo;
        for (NSMutableDictionary *sn in snaps) {
            RedNaviMTLBuffer *sb = sn[@"buf"];
            if (!sb || !sb->b) continue;
            NSData *old = sn[@"data"]; const uint8_t *bp = rn_bufp(sb->b, [sn[@"off"] unsignedLongValue]);
            if (bp && memcmp(bp, old.bytes, old.length)) {
                rn_log("  REWRITTEN: draw #%u's vertex data (buffer %p offset %lu) changed before draw #%u was encoded", [sn[@"n"] unsignedIntValue], sb, [sn[@"off"] unsignedLongValue], drawNo);
                sn[@"data"] = [NSData dataWithBytes:bp length:old.length];
            }
        }
        if (d->bufs[0][1] && rn_bufp(d->bufs[0][1]->b, 0)) [snaps addObject:[@{@"buf": d->bufs[0][1], @"off": @(d->offs[0][1]), @"n": @(drawNo), @"data": [NSData dataWithBytes:(const uint8_t *)rn_vk_buffer_contents(d->bufs[0][1]->b) + d->offs[0][1] length:96]} mutableCopy]];
        drawNo++;
        char bl[400] = ""; int o2 = 0;
        for (int st = 0; st < 2; st++) for (int i = 0; i < RN_MTL_SLOTS; i++) { if (d->bufs[st][i] && o2 < 360) o2 += snprintf(bl + o2, sizeof(bl) - o2, " %c%d=%p+%lu", st ? 'f' : 'v', i, d->bufs[st][i], (unsigned long)d->offs[st][i]); else if (d->bytesAt[st][i] && o2 < 360) o2 += snprintf(bl + o2, sizeof(bl) - o2, " %c%d=bytes(%lu)", st ? 'f' : 'v', i, (unsigned long)d->bytesAt[st][i].length); }
        rn_log("  encode: draw #%u binds:%s", drawNo - 1, bl);
    }
    if ((rn_diag && getenv("RN_LOG_BUFFERS")) && d->bufs[0][1] && rn_bufp(d->bufs[0][1]->b, 0)) {                // the same bytes as at run time, to tell whether the arena is rewritten in between
        const uint8_t *bp = (const uint8_t *)rn_vk_buffer_contents(d->bufs[0][1]->b) + d->offs[0][1];
        char hx[100] = ""; for (int j = 0; j < 32; j++) snprintf(hx + 2 * j, 4, "%02x", bp[j]);
        rn_log("  encode: draw %lu of the pass, v buffer 1 %p offset %lu: %s", (unsigned long)pass->draws.count, d->bufs[0][1], (unsigned long)d->offs[0][1], hx);
    }
    [pass->draws addObject:d];
}
- (void)drawIndexedPrimitives:(MTLPrimitiveType)type indexCount:(NSUInteger)count indexType:(MTLIndexType)indexType indexBuffer:(id<MTLBuffer>)indexBuffer indexBufferOffset:(NSUInteger)offset
                instanceCount:(NSUInteger)instances baseVertex:(NSInteger)baseVertex baseInstance:(NSUInteger)base {
    if (!pso) { rn_log("indexed draw without a render pipeline state"); return; }
    if (pso->discard) return;
    [self drawPrimitives:type vertexStart:0 vertexCount:count instanceCount:instances baseInstance:base];
    RNDraw *d = pass->draws.lastObject;
    d->indexBuf = (RedNaviMTLBuffer *)indexBuffer; d->indexOffset = offset; d->index32 = indexType == MTLIndexTypeUInt32; d->baseVertex = (int32_t)baseVertex;
}
- (void)drawIndexedPrimitives:(MTLPrimitiveType)type indexCount:(NSUInteger)count indexType:(MTLIndexType)indexType indexBuffer:(id<MTLBuffer>)indexBuffer indexBufferOffset:(NSUInteger)offset instanceCount:(NSUInteger)instances {
    [self drawIndexedPrimitives:type indexCount:count indexType:indexType indexBuffer:indexBuffer indexBufferOffset:offset instanceCount:instances baseVertex:0 baseInstance:0];
}
- (void)drawIndexedPrimitives:(MTLPrimitiveType)type indexCount:(NSUInteger)count indexType:(MTLIndexType)indexType indexBuffer:(id<MTLBuffer>)indexBuffer indexBufferOffset:(NSUInteger)offset {
    [self drawIndexedPrimitives:type indexCount:count indexType:indexType indexBuffer:indexBuffer indexBufferOffset:offset instanceCount:1 baseVertex:0 baseInstance:0];
}
- (void)drawPrimitives:(MTLPrimitiveType)type vertexStart:(NSUInteger)start vertexCount:(NSUInteger)count instanceCount:(NSUInteger)instances { [self drawPrimitives:type vertexStart:start vertexCount:count instanceCount:instances baseInstance:0]; }
- (void)drawPrimitives:(MTLPrimitiveType)type vertexStart:(NSUInteger)start vertexCount:(NSUInteger)count { [self drawPrimitives:type vertexStart:start vertexCount:count instanceCount:1 baseInstance:0]; }
- (void)endEncoding { if (ended) return; ended = YES; [cb->records addObject:pass]; }
- (void)memoryBarrierWithScope:(MTLBarrierScope)scope afterStages:(MTLRenderStages)a beforeStages:(MTLRenderStages)b {}
- (void)insertDebugSignpost:(NSString *)string {}
- (void)pushDebugGroup:(NSString *)string {}
- (void)popDebugGroup {}
@end

// Time spent in -commit (the work runs on the caller's thread): a line every five seconds, to see where a slow client waits.
// Where a commit spends its time (logged with the 5 s line): 0 whole render passes, 1 the Vulkan part of them, 2 waiting for the card, 3 copying surfaces and buffers in, 4 caller buffers in and out,
// 5 render pipelines made (translation and Vulkan), 6 the completed handlers. Ticks of mach_absolute_time.
extern uint64_t rn_vk_fence_ticks;
extern uint64_t rn_vk_bufstat[6];
extern uint64_t rn_vk_imgstat[3];
extern uint64_t rn_vk_cbstat[2];
extern void (*rn_vk_cbatch_hook)(const char *prog, int on);
static void rn_cbatch_said(const char *prog, int on) { rn_log("compute batching %s for %s", on ? "on" : "off", prog); }
__attribute__((constructor)) static void rn_cbatch_hook_set(void) { rn_vk_cbatch_hook = rn_cbatch_said; }
static _Atomic uint64_t g_ph[8];
static inline void rn_ph(int i, uint64_t t0) { atomic_fetch_add(&g_ph[i], mach_absolute_time() - t0); }
static _Atomic unsigned long g_sc_copy, g_sc_skip, g_sc_bytes, g_sc_first;   // rn_shadow_load: copies made, skipped by the seed, bytes copied, copies of a texture's first use
static _Atomic uint64_t g_pfail, g_pfailbad, g_pscan, g_pfill, g_pnodirect;   // measurement: passes that failed (rc, and of them those with an error text), into scanout surfaces, only fills, scanout surface without a card image
static _Atomic uint64_t g_frames, g_framegapmax, g_framelast, g_framelong, g_passes;   // frames that reached the scanout, the longest gap between two (ticks), gaps over 12 ms, render passes
// Measurement: a frame that comes from the same card copy as the one before it. CoreDisplay goes round its ring, so two in a row from one surface mean that one frame of the
// compositor was spread over two command buffers, and the first copy put an unfinished picture on the screen. Counted in all, and those less than 4 ms after the one before.
static _Atomic uint64_t g_framesame, g_framesamefast;
static _Atomic(void *) g_framesrc;
static void rn_frame_note(void *src) {
    static mach_timebase_info_data_t tb;
    if (!tb.denom) mach_timebase_info(&tb);
    const uint64_t now = mach_absolute_time(), last = atomic_exchange(&g_framelast, now);
    const BOOL same = atomic_exchange(&g_framesrc, src) == src;
    atomic_fetch_add(&g_frames, 1);
    if (!last) return;
    const uint64_t gap = (now - last) * tb.numer / tb.denom;          // ns
    if (same) { atomic_fetch_add(&g_framesame, 1); if (gap < 4000000ull) atomic_fetch_add(&g_framesamefast, 1); }
    uint64_t m = atomic_load(&g_framegapmax);
    while (gap > m && !atomic_compare_exchange_weak(&g_framegapmax, &m, gap)) {}
    if (gap > 12000000ull) atomic_fetch_add(&g_framelong, 1);
}
// Measurement: which kinds of render pass there are (target size, first fragment function, scanout or not), how many and how much time they took in 5 s; the biggest few are logged with the statistics.
typedef struct { char key[96]; uint64_t n, ticks; } RNPassKind;
static RNPassKind g_pk[48]; static unsigned g_pkn; static pthread_mutex_t g_pkmu = PTHREAD_MUTEX_INITIALIZER;
static void rn_passkind_note(RNRenderPass *rp, uint64_t ticks) {
    if (!rn_diag || !rp->nt || !rp->tex[0]) return;
    RedNaviMTLTexture *t = rp->tex[0]->parent ? rp->tex[0]->parent : rp->tex[0];
    char key[96]; RNDraw *d0 = rp->draws.count ? rp->draws[0] : nil;
    snprintf(key, sizeof key, "%lux%lu pf%lu%s %lu draws, %s", (unsigned long)t->w, (unsigned long)t->h, (unsigned long)rp->tex[0]->pf, t->displayScan ? " SCAN" : "", (unsigned long)rp->draws.count, d0 && d0->pso && d0->pso->names[1] ? d0->pso->names[1].UTF8String : "-");
    pthread_mutex_lock(&g_pkmu);
    unsigned i = 0; while (i < g_pkn && strcmp(g_pk[i].key, key)) i++;
    if (i == g_pkn && g_pkn < 48) { strcpy(g_pk[g_pkn].key, key); g_pk[g_pkn].n = g_pk[g_pkn].ticks = 0; g_pkn++; }
    if (i < g_pkn) { g_pk[i].n++; g_pk[i].ticks += ticks; }
    pthread_mutex_unlock(&g_pkmu);
}
static void rn_passkind_report(void) {
    static mach_timebase_info_data_t tb; if (!tb.denom) mach_timebase_info(&tb);
    pthread_mutex_lock(&g_pkmu);
    for (int r = 0; r < 6; r++) {
        unsigned best = g_pkn; for (unsigned i = 0; i < g_pkn; i++) if (g_pk[i].n && (best == g_pkn || g_pk[i].ticks > g_pk[best].ticks)) best = i;
        if (best == g_pkn) break;
        rn_log("pass kind: %s: %llu passes, %.1f ms in all", g_pk[best].key, (unsigned long long)g_pk[best].n, (double)g_pk[best].ticks * tb.numer / tb.denom / 1e6);
        g_pk[best].n = 0;
    }
    for (unsigned i = 0; i < g_pkn; i++) g_pk[i].n = g_pk[i].ticks = 0;
    g_pkn = 0;
    pthread_mutex_unlock(&g_pkmu);
}
static void rn_prof_line(const char *t) { rn_log("%s", t); }
static void rn_commit_stats(uint64_t ticks) {
    if (!rn_diag) return;                                // the statistics are diagnostics: only with /Users/Shared/rednavi-log
    static mach_timebase_info_data_t tb;
    static uint64_t sum, worst, count, since;
    static os_unfair_lock lock = OS_UNFAIR_LOCK_INIT;
    if (!tb.denom) mach_timebase_info(&tb);
    os_unfair_lock_lock(&lock);
    sum += ticks; count++; if (ticks > worst) worst = ticks;
    const uint64_t now = mach_absolute_time();
    if (!since) since = now;
    if ((now - since) * tb.numer / tb.denom > 5000000000ull) {
        { double ph[8]; for (int i = 0; i < 8; i++) ph[i] = (double)atomic_exchange(&g_ph[i], 0) * tb.numer / tb.denom / 1e6; ph[2] = (double)__atomic_exchange_n(&rn_vk_fence_ticks, 0, __ATOMIC_RELAXED) * tb.numer / tb.denom / 1e6;
          rn_log("compute: %llu dispatches batched, %llu batch submits", __atomic_exchange_n(&rn_vk_cbstat[0], 0, __ATOMIC_RELAXED), __atomic_exchange_n(&rn_vk_cbstat[1], 0, __ATOMIC_RELAXED));
          rn_vk_prof_dump(rn_prof_line);
          rn_log("commit time in ms: render passes %.0f (vulkan %.0f, card wait %.0f), surfaces in %.0f, caller buffers %.0f, pipelines %.0f, handlers %.0f", ph[0], ph[1], ph[2], ph[3], ph[4], ph[5], ph[6]); }
        { uint64_t bs[6]; for (int i = 0; i < 5; i++) bs[i] = __atomic_exchange_n(&rn_vk_bufstat[i], 0, __ATOMIC_RELAXED); bs[5] = rn_vk_bufstat[5];
          { extern uint64_t rn_vk_bytesstat[2]; rn_log("setBytes: %llu copies, %llu bytes", __atomic_exchange_n(&rn_vk_bytesstat[0], 0, __ATOMIC_RELAXED), __atomic_exchange_n(&rn_vk_bytesstat[1], 0, __ATOMIC_RELAXED)); }
          rn_log("buffer cache: %llu hits, %llu small misses, %llu big (largest %llu bytes), %llu kept, %llu dropped", bs[0], bs[1], bs[2], bs[5], bs[3], bs[4]); }
        { uint64_t is[3]; for (int i = 0; i < 3; i++) is[i] = __atomic_exchange_n(&rn_vk_imgstat[i], 0, __ATOMIC_RELAXED);
          rn_log("images: %llu reused from the pool, %llu made, %llu kept on free", is[0], is[1], is[2]); }
        rn_passkind_report();
        rn_log("card copies of surfaces: %lu made (%lu MB, %lu first uses), %lu skipped by the seed, %llu images taken from the parked ones", atomic_exchange(&g_sc_copy, 0), atomic_exchange(&g_sc_bytes, 0) >> 20, atomic_exchange(&g_sc_first, 0), atomic_exchange(&g_sc_skip, 0), (unsigned long long)atomic_exchange(&g_vcp_hit, 0));
        rn_log("zero copy images: %llu taken from the parked ones, %llu made", (unsigned long long)atomic_exchange(&g_zcp_hit, 0), (unsigned long long)atomic_exchange(&g_zcp_miss, 0));
        rn_log("passes: %llu failed (%llu with an error text), %llu into scanout surfaces (%llu not direct, %llu only a fill)", (unsigned long long)atomic_exchange(&g_pfail, 0), (unsigned long long)atomic_exchange(&g_pfailbad, 0), (unsigned long long)atomic_exchange(&g_pscan, 0), (unsigned long long)atomic_exchange(&g_pnodirect, 0), (unsigned long long)atomic_exchange(&g_pfill, 0));
        rn_log("frames: %llu reached the scanout in 5 s, longest gap %.1f ms, %llu gaps over 12 ms, %llu render passes, %llu from the same surface as the frame before (%llu of them within 4 ms)", (unsigned long long)atomic_exchange(&g_frames, 0), (double)atomic_exchange(&g_framegapmax, 0) / 1e6, (unsigned long long)atomic_exchange(&g_framelong, 0), (unsigned long long)atomic_exchange(&g_passes, 0), (unsigned long long)atomic_exchange(&g_framesame, 0), (unsigned long long)atomic_exchange(&g_framesamefast, 0));
        rn_log("heaps: %ld with memory alive (%ld MB), buffers %ld MB in all; in 5 s %ld buffers placed, %ld made aliasable, %ld that did not fit", (long)g_hb_live, (long)g_hb_bytes >> 20,
               (long)g_proc_buf_bytes >> 20, (long)atomic_exchange(&g_hb_new, 0), (long)atomic_exchange(&g_hb_alias, 0), (long)atomic_exchange(&g_hb_reuse, 0));
        rn_log("commit: %llu command buffers in 5 s, %.2f ms each on average, %.2f ms at worst; textures alive %ld (%lu MB), made so far %ld", count, (double)sum * tb.numer / tb.denom / 1e6 / count, (double)worst * tb.numer / tb.denom / 1e6, (long)g_tex_live, (unsigned long)g_tex_bytes >> 20, (long)g_tex_made);
        sum = worst = count = 0; since = now;
        rn_sites_report();
    }
    os_unfair_lock_unlock(&lock);
}

// Pass-by-pass capture (touch /Users/Shared/rednavi-passdump-arm: each touch makes one capture per process): every render pass of the next frame
// that has a target of 48 pixels or more on both sides is written as /private/var/tmp/rnpass/<n>_<w>x<h>.png (its first target as the card has it after the pass, read back through the host
// copy), with a line in index.txt (shaders of the first and last draw, formats, load and store, count of NaN and Inf texels of a 16-bit float target; those texels are drawn magenta and cyan).
// The next 80 passes, in the order they ran (a window that redraws, like Activity Monitor with its graphs, gives its own passes, then the final pass into the scanout).
static int g_pd_left; static unsigned g_pd_seq;
// The last source bytes rn_srcdump read, per IOSurface (RGBA, rows packed), for rn_cmpdump.
static struct { unsigned id; uint8_t *px; size_t w, h, pitch; BOOL compared; } g_src_cache[8]; static unsigned g_src_next;
static pthread_mutex_t g_src_lock = PTHREAD_MUTEX_INITIALIZER;   // commit bodies of several queues can reach the capture code at once
static float rn_half(uint16_t h) {
    const uint32_t e = (h >> 10) & 31, m = h & 1023; float f;
    if (!e) f = ldexpf((float)m, -24); else if (e == 31) f = m ? NAN : INFINITY; else f = ldexpf((float)(m | 1024), (int)e - 25);
    return (h & 0x8000) ? -f : f;
}
static char g_pd_dir[96];
// The second colour target of a pass (the path passes accumulate their coverage there, the PNG of the first target stays black): <dir>/<n>_t1_<w>x<h>.png, red and green are the absolute values of the first two channels.
static void rn_passdump_t1(RNRenderPass *rp, rn_vk_image *img) {
    RedNaviMTLTexture *t = rp->nt > 1 ? rp->tex[1] : nil;
    if (!t || !img || t->w < 16 || t->h < 16 || (t->pf != MTLPixelFormatRG16Float && t->pf != MTLPixelFormatRGBA16Float)) return;
    const uint16_t *h = (const uint16_t *)rn_vk_image_staging(img);
    if (!h) return;
    const size_t n = t->w * t->h, ch = t->pf == MTLPixelFormatRG16Float ? 2 : 4;
    uint8_t *px = malloc(n * 4);
    if (!px) return;
    size_t nnan[2] = {0, 0}, ninf[2] = {0, 0}, nbig[2] = {0, 0}; float vmax[2] = {0, 0};
    for (size_t i = 0; i < n; i++) {
        for (int k = 0; k < 2; k++) { const uint16_t hh = h[ch * i + k]; if ((hh & 0x7c00) == 0x7c00) { if (hh & 0x3ff) nnan[k]++; else ninf[k]++; } else { float fv = fabsf(rn_half(hh)); if (fv > 1) nbig[k]++; if (fv > vmax[k]) vmax[k] = fv; } }
        for (int k = 0; k < 2; k++) { float v = fabsf(rn_half(h[ch * i + k])); if (v != v) v = 1; px[4*i + k] = (uint8_t)((v > 1 ? 1 : v) * 255.f + .5f); }
        px[4*i+2] = 0; px[4*i+3] = 255;
    }
    { char sp[256]; snprintf(sp, sizeof(sp), "%s/t1stats.txt", g_pd_dir); FILE *sf = fopen(sp, "a"); if (sf) { fprintf(sf, "%03u %lux%lu ch0 nan %zu inf %zu >1 %zu max %g | ch1 nan %zu inf %zu >1 %zu max %g\n", g_pd_seq, (unsigned long)t->w, (unsigned long)t->h, nnan[0], ninf[0], nbig[0], vmax[0], nnan[1], ninf[1], nbig[1], vmax[1]); fclose(sf); chmod(sp, 0644); } }
    { char rpn[256]; snprintf(rpn, sizeof(rpn), "%s/%03u_t1raw_%lux%lu.bin", g_pd_dir, g_pd_seq, (unsigned long)t->w, (unsigned long)t->h); FILE *rf = fopen(rpn, "wb");
      if (rf) { for (size_t i = 0; i < n; i++) { float two[2] = {rn_half(h[ch * i]), rn_half(h[ch * i + 1])}; fwrite(two, 4, 2, rf); } fclose(rf); chmod(rpn, 0644); } }
    char path[256]; snprintf(path, sizeof(path), "%s/%03u_t1_%lux%lu.png", g_pd_dir, g_pd_seq, (unsigned long)t->w, (unsigned long)t->h);
    CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
    CGDataProviderRef dp = CGDataProviderCreateWithData(NULL, px, n * 4, NULL);
    CGImageRef im = CGImageCreate(t->w, t->h, 8, 32, t->w * 4, cs, kCGImageAlphaNoneSkipLast | kCGBitmapByteOrderDefault, dp, NULL, false, kCGRenderingIntentDefault);
    CFURLRef url = CFURLCreateFromFileSystemRepresentation(NULL, (const UInt8 *)path, strlen(path), false);
    CGImageDestinationRef dst = im ? CGImageDestinationCreateWithURL(url, CFSTR("public.png"), 1, NULL) : NULL;
    if (dst) { CGImageDestinationAddImage(dst, im, NULL); CGImageDestinationFinalize(dst); CFRelease(dst); chmod(path, 0644); }
    CFRelease(url); if (im) CGImageRelease(im); CGDataProviderRelease(dp); CGColorSpaceRelease(cs);
    free(px);
}
// Called by rn_vk once the batch has run: the target of pass <seq> after draw <draw>, as <dir>/snap_<seq>_d<draw>.png.
static void rn_snap_write(unsigned seq, unsigned draw, uint32_t w, uint32_t h, const uint8_t *bgra) {
    if (!g_pd_dir[0]) return;
    uint8_t *px = malloc((size_t)w * h * 4);
    if (!px) return;
    for (size_t i = 0; i < (size_t)w * h; i++) { px[i * 4] = bgra[i * 4 + 2]; px[i * 4 + 1] = bgra[i * 4 + 1]; px[i * 4 + 2] = bgra[i * 4]; px[i * 4 + 3] = 255; }
    if (w == h && w <= 256) {   // a shadow pass: the target with its alpha, as the card has it after this draw
        char rp_[256]; snprintf(rp_, sizeof(rp_), "%s/snap_%03u_d%03u_%ux%u.raw", g_pd_dir, seq, draw, w, h);
        FILE *rf = fopen(rp_, "wb"); if (rf) { fwrite(bgra, 4, (size_t)w * h, rf); fclose(rf); chmod(rp_, 0644); }
    }
    char path[256]; snprintf(path, sizeof(path), "%s/snap_%03u_d%03u.png", g_pd_dir, seq, draw);
    CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
    CGDataProviderRef dp = CGDataProviderCreateWithData(NULL, px, (size_t)w * h * 4, NULL);
    CGImageRef im = CGImageCreate(w, h, 8, 32, (size_t)w * 4, cs, kCGImageAlphaNoneSkipLast | kCGBitmapByteOrderDefault, dp, NULL, false, kCGRenderingIntentDefault);
    CFURLRef url = CFURLCreateFromFileSystemRepresentation(NULL, (const UInt8 *)path, strlen(path), false);
    CGImageDestinationRef dst = im ? CGImageDestinationCreateWithURL(url, CFSTR("public.png"), 1, NULL) : NULL;
    if (dst) { CGImageDestinationAddImage(dst, im, NULL); CGImageDestinationFinalize(dst); CFRelease(dst); chmod(path, 0644); }
    CFRelease(url); if (im) CGImageRelease(im); CGDataProviderRelease(dp); CGColorSpaceRelease(cs);
    free(px);
}
// A texture whose card copy differs from its host copy, as <dir>/tex_<pass>_d<draw>.png: host copy on the left, card copy on the right, eight times larger (one byte per texel as grey,
// two as red and green, four as colour on the top row and alpha as grey on the bottom row).
static void rn_tex_pair_png(unsigned seq, unsigned draw, uint32_t w, uint32_t h, unsigned texel, const uint8_t *hc, const uint8_t *cc) {
    if (!g_pd_dir[0] || !w || !h || (texel != 1 && texel != 2 && texel != 4)) return;
    const unsigned S = 8, G = 16, rows = texel == 4 ? 2 : 1;
    const size_t W = (size_t)w * S * 2 + G, H = (size_t)h * S * rows;
    uint8_t *px = calloc(W * H, 4);
    if (!px) return;
    for (int side = 0; side < 2; side++) {
        const uint8_t *src = side ? cc : hc;
        for (size_t y = 0; y < h; y++) for (size_t x = 0; x < w; x++) {
            const uint8_t *t = src + (y * w + x) * texel; uint8_t c[4] = {0, 0, 0, 255}, a[4] = {0, 0, 0, 255};
            if (texel == 1) { c[0] = c[1] = c[2] = t[0]; }
            else if (texel == 2) { c[0] = t[0]; c[1] = t[1]; }
            else { c[0] = t[2]; c[1] = t[1]; c[2] = t[0]; a[0] = a[1] = a[2] = t[3]; }
            for (unsigned r = 0; r < rows; r++) for (unsigned dy = 0; dy < S; dy++) for (unsigned dx = 0; dx < S; dx++) {
                uint8_t *d = px + (((y + r * h) * S + dy) * W + (side ? w * S + G : 0) + x * S + dx) * 4;
                memcpy(d, r ? a : c, 4);
            }
        }
    }
    char path[256]; snprintf(path, sizeof(path), "%s/tex_%03u_d%03u.png", g_pd_dir, seq, draw);
    CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
    CGDataProviderRef dp = CGDataProviderCreateWithData(NULL, px, W * H * 4, NULL);
    CGImageRef im = CGImageCreate(W, H, 8, 32, W * 4, cs, kCGImageAlphaNoneSkipLast | kCGBitmapByteOrderDefault, dp, NULL, false, kCGRenderingIntentDefault);
    CFURLRef url = CFURLCreateFromFileSystemRepresentation(NULL, (const UInt8 *)path, strlen(path), false);
    CGImageDestinationRef dst = im ? CGImageDestinationCreateWithURL(url, CFSTR("public.png"), 1, NULL) : NULL;
    if (dst) { CGImageDestinationAddImage(dst, im, NULL); CGImageDestinationFinalize(dst); CFRelease(dst); chmod(path, 0644); }
    CFRelease(url); if (im) CGImageRelease(im); CGDataProviderRelease(dp); CGColorSpaceRelease(cs);
    free(px);
}
static int g_pd_small = 400;        // passes of small targets that may still be dumped (they do not count against g_pd_left)
static BOOL rn_passdump_on(void) {
    // /Users/Shared/rednavi-passdump-live: while the file exists the budgets are refilled whenever they run out, so a long gesture (dragging a window, 60 frames a second) is captured whole.
    // The captures are large (a few MB a frame): create the file, do the gesture for a few seconds, remove it.
#ifdef RN_ICON_DEBUG
    {   // debug build: the sandboxed icon services cannot see the arm file nor write /private/var/tmp; the first passes after their start go to their own temporary folder
        static int done; extern const char *getprogname(void);
        if (!done && !strcmp(getprogname(), "iconservicesagent")) {
            done = 1;
            char tmp[256];
            if (confstr(_CS_DARWIN_USER_TEMP_DIR, tmp, sizeof(tmp))) {
                snprintf(g_pd_dir, sizeof(g_pd_dir), "%srnpass-%d", tmp, (int)getpid());
                mkdir(g_pd_dir, 0755); chmod(g_pd_dir, 0755);
                g_pd_left = 2000; g_pd_small = 4000; g_pd_seq = 0; rn_vk_snap_hook = rn_snap_write;
                rn_log("icon debug: passes dumped into %s", g_pd_dir);
            }
        }
        if (g_pd_left > 0 && !strcmp(getprogname(), "iconservicesagent")) return YES;
    }
#endif
    if (!rn_diag) return NO;                // a stat every 20 ms of passes otherwise
    static struct timespec lastLive; struct timespec nowt; clock_gettime(CLOCK_MONOTONIC, &nowt);
    if (g_pd_left <= 0 && (nowt.tv_sec - lastLive.tv_sec) * 1000 + (nowt.tv_nsec - lastLive.tv_nsec) / 1000000 >= 20) {
        lastLive = nowt;
        struct stat lst;
        if (stat("/Users/Shared/rednavi-passdump-live", &lst) == 0) {
            if (!g_pd_dir[0]) {
                mkdir("/private/var/tmp/rnpass", 0755); chmod("/private/var/tmp/rnpass", 01777);
                snprintf(g_pd_dir, sizeof(g_pd_dir), "/private/var/tmp/rnpass/%d", (int)getpid());
                mkdir(g_pd_dir, 0755); chmod(g_pd_dir, 0755);
                g_pd_seq = 0; rn_vk_snap_hook = rn_snap_write;
            }
            g_pd_left = 240; g_pd_small = 400;
        }
    }
    if (g_pd_left > 0) return YES;
    // A touch of the file arms one capture: the file's modification time is compared with the one this process last acted on (WindowServer runs as _windowserver and cannot remove
    // a file of the user in /Users/Shared). Each process writes into its own directory, /private/var/tmp/rnpass/<pid>.
    static time_t seen; struct stat st;
    if (stat("/Users/Shared/rednavi-passdump-arm", &st) != 0 || st.st_mtime == seen) return NO;
    seen = st.st_mtime;
    mkdir("/private/var/tmp/rnpass", 0755); chmod("/private/var/tmp/rnpass", 01777);
    snprintf(g_pd_dir, sizeof(g_pd_dir), "/private/var/tmp/rnpass/%d", (int)getpid());
    mkdir(g_pd_dir, 0755); chmod(g_pd_dir, 0755);
    g_pd_left = 240; g_pd_small = 400; g_pd_seq = 0;
    rn_vk_snap_hook = rn_snap_write;
    return YES;
}
static void rn_passdump(RNRenderPass *rp, rn_vk_image *img, NSUInteger nd) {
    RedNaviMTLTexture *t = rp->tex[0];
    if (!t || !img || t->w < 16 || t->h < 16) return;
    const uint8_t *src = rn_vk_image_staging(img);
    if (!src) return;
    const size_t n = t->w * t->h;
    const MTLPixelFormat pf = t->pf;
    uint8_t *px = malloc(n * 4);
    if (!px) return;
    unsigned long nan = 0, inf = 0; BOOL ok = YES;
    if (pf == MTLPixelFormatBGRA8Unorm || pf == MTLPixelFormatBGRA8Unorm_sRGB || pf == MTLPixelFormatRGBA8Unorm || pf == MTLPixelFormatRGBA8Unorm_sRGB) {
        const BOOL bgra = pf == MTLPixelFormatBGRA8Unorm || pf == MTLPixelFormatBGRA8Unorm_sRGB;
        for (size_t i = 0; i < n; i++) { px[4*i] = src[4*i + (bgra ? 2 : 0)]; px[4*i+1] = src[4*i+1]; px[4*i+2] = src[4*i + (bgra ? 0 : 2)]; px[4*i+3] = 255; }
    } else if (pf == MTLPixelFormatRGBA16Float) {
        const uint16_t *h = (const uint16_t *)src;
        for (size_t i = 0; i < n; i++) {
            float c[4]; for (int k = 0; k < 4; k++) c[k] = rn_half(h[4*i + k]);
            if (c[0] != c[0] || c[1] != c[1] || c[2] != c[2]) { nan++; px[4*i] = 255; px[4*i+1] = 0; px[4*i+2] = 255; px[4*i+3] = 255; continue; }
            if (isinf(c[0]) || isinf(c[1]) || isinf(c[2])) { inf++; px[4*i] = 0; px[4*i+1] = 255; px[4*i+2] = 255; px[4*i+3] = 255; continue; }
            for (int k = 0; k < 3; k++) { float v = c[k] < 0 ? 0 : c[k] > 1 ? 1 : c[k]; px[4*i + k] = (uint8_t)(v * 255.f + .5f); }
            px[4*i+3] = 255;
        }
    } else if (pf == MTLPixelFormatR8Unorm) {
        for (size_t i = 0; i < n; i++) { px[4*i] = px[4*i+1] = px[4*i+2] = src[i]; px[4*i+3] = 255; }
    } else if (pf == MTLPixelFormatBGR10A2Unorm) {      // the lock screen's surfaces: blue in the low 10 bits, red in bits 20-29
        const uint32_t *w32 = (const uint32_t *)src;
        for (size_t i = 0; i < n; i++) { const uint32_t v = w32[i]; px[4*i] = (uint8_t)((v >> 22) & 0xff); px[4*i+1] = (uint8_t)((v >> 12) & 0xff); px[4*i+2] = (uint8_t)((v >> 2) & 0xff); px[4*i+3] = 255; }
    } else ok = NO;
    char path[256]; snprintf(path, sizeof(path), "%s/%03u_%lux%lu.png", g_pd_dir, g_pd_seq, (unsigned long)t->w, (unsigned long)t->h);
    if (ok) {
        CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
        CGDataProviderRef dp = CGDataProviderCreateWithData(NULL, px, n * 4, NULL);
        CGImageRef im = CGImageCreate(t->w, t->h, 8, 32, t->w * 4, cs, kCGImageAlphaNoneSkipLast | kCGBitmapByteOrderDefault, dp, NULL, false, kCGRenderingIntentDefault);
        CFURLRef url = CFURLCreateFromFileSystemRepresentation(NULL, (const UInt8 *)path, strlen(path), false);
        CGImageDestinationRef dst = im ? CGImageDestinationCreateWithURL(url, CFSTR("public.png"), 1, NULL) : NULL;
        if (dst) { CGImageDestinationAddImage(dst, im, NULL); CGImageDestinationFinalize(dst); CFRelease(dst); chmod(path, 0644); }
        CFRelease(url); if (im) CGImageRelease(im); CGDataProviderRelease(dp); CGColorSpaceRelease(cs);
    }
    if (t->w == t->h && t->w >= 93 && t->w <= 256 && (pf == MTLPixelFormatBGRA8Unorm || pf == MTLPixelFormatBGRA8Unorm_sRGB || pf == MTLPixelFormatRGBA8Unorm)) {   // the shadow shapes: the PNG drops the alpha, so the target as the card has it
        char rpth[256]; snprintf(rpth, sizeof(rpth), "%s/%03u_%lux%lu_target.raw", g_pd_dir, g_pd_seq, (unsigned long)t->w, (unsigned long)t->h);
        FILE *rf = fopen(rpth, "wb"); if (rf) { fwrite(src, 4, n, rf); fclose(rf); chmod(rpth, 0644); }
    }
    if (ok && t->surf && (pf == MTLPixelFormatBGRA8Unorm || pf == MTLPixelFormatBGRA8Unorm_sRGB)) rn_cmpdump(t->surf, t->w, t->h, px, g_pd_seq);
    free(px);
    RNDraw *d0 = nd ? rp->draws[0] : nil, *d1 = nd ? rp->draws[nd - 1] : nil;
    char ipath[256]; snprintf(ipath, sizeof(ipath), "%s/index.txt", g_pd_dir);
    FILE *f = fopen(ipath, "a");
    if (f) {
        fprintf(f, "%03u %lux%lu pf %lu %s: %lu draws, first %s + %s, last %s + %s, blend %d, targets %u, clear %d store %d, surf %u%s%s\n", g_pd_seq, (unsigned long)t->w, (unsigned long)t->h, (unsigned long)pf, ok ? "png" : "FORMAT NOT DUMPED", (unsigned long)nd,
                d0 && d0->pso && d0->pso->names[0] ? d0->pso->names[0].UTF8String : "-", d0 && d0->pso && d0->pso->names[1] ? d0->pso->names[1].UTF8String : "-",
                d1 && d1->pso && d1->pso->names[0] ? d1->pso->names[0].UTF8String : "-", d1 && d1->pso && d1->pso->names[1] ? d1->pso->names[1].UTF8String : "-",
                d0 && d0->pso ? d0->pso->blend[0].enabled : 0, rp->nt, rp->clear[0], rp->store[0], t->surf ? (unsigned)IOSurfaceGetID(t->surf) : 0u, nan ? " NaN" : "", inf ? " Inf" : "");
        if (nan || inf) fprintf(f, "    %lu NaN texels, %lu Inf texels\n", nan, inf);
        fclose(f); chmod(ipath, 0644);
    }
    {   // every draw of the pass: shaders, the rectangle it covers (viewport and scissor), blend, and the textures it samples (size, format, IOSurface), as <n>_draws.txt
        char dpath[256]; snprintf(dpath, sizeof(dpath), "%s/%03u_draws.txt", g_pd_dir, g_pd_seq);
        FILE *df = fopen(dpath, "w");
        if (df) {
            for (NSUInteger q = 0; q < rp->nt; q++) fprintf(df, "target %lu @%p\n", (unsigned long)q, rp->tex[q] ? (void *)rp->tex[q]->img : NULL);
            for (NSUInteger k = 0; k < nd; k++) {
                RNDraw *d = rp->draws[k];
                int x0 = 0, y0 = 0, x1 = (int)t->w, y1 = (int)t->h;
                if (d->hasViewport) { x0 = (int)d->viewport[0]; y0 = (int)d->viewport[1]; x1 = (int)(d->viewport[0] + d->viewport[2]); y1 = (int)(d->viewport[1] + d->viewport[3]); }
                if (d->hasScissor) { int a = (int)d->scissor[0], b = (int)d->scissor[1], c = a + (int)d->scissor[2], e = b + (int)d->scissor[3]; if (a > x0) x0 = a; if (b > y0) y0 = b; if (c < x1) x1 = c; if (e < y1) y1 = e; }
                fprintf(df, "%3lu %s + %s [%s ; %s] rect (%d,%d)-(%d,%d) blend %d prim %d %u verts x %u inst: [b1 en %d src %u/%u dst %u/%u op %u/%u wm %x; b0 wm %x] cull %u cw %d", (unsigned long)k, d->pso && d->pso->names[0] ? d->pso->names[0].UTF8String : "-", d->pso && d->pso->names[1] ? d->pso->names[1].UTF8String : "-", d->pso && d->pso->variant[0] ? d->pso->variant[0].UTF8String : "-", d->pso && d->pso->variant[1] ? d->pso->variant[1].UTF8String : "-",
                        x0, y0, x1, y1, d->pso ? d->pso->blend[0].enabled : 0, (int)d->prim, (unsigned)d->vertexCount, (unsigned)d->instanceCount,
                        d->pso ? d->pso->blend[1].enabled : 0, d->pso ? (unsigned)d->pso->blend[1].src_rgb : 0, d->pso ? (unsigned)d->pso->blend[1].src_a : 0, d->pso ? (unsigned)d->pso->blend[1].dst_rgb : 0, d->pso ? (unsigned)d->pso->blend[1].dst_a : 0, d->pso ? (unsigned)d->pso->blend[1].op_rgb : 0, d->pso ? (unsigned)d->pso->blend[1].op_a : 0, d->pso ? (unsigned)d->pso->blend[1].write_mask : 0, d->pso ? (unsigned)d->pso->blend[0].write_mask : 0, d->cull, (int)d->clockwise);
                for (int st = 0; st < 2; st++) for (int i = 0; i < RN_MTL_SLOTS; i++) {
                    RedNaviMTLTexture *tx = d->texs[st][i];
                    if (tx) fprintf(df, " %c%d=%lux%lu/pf%lu/surf%u%s@%p", st ? 'f' : 'v', i, (unsigned long)tx->w, (unsigned long)tx->h, (unsigned long)tx->pf, tx->surf ? (unsigned)IOSurfaceGetID(tx->surf) : 0u, tx->img && rn_vk_image_is_host(tx->img) ? "H" : "", (void *)tx->img);
                }
                fputc('\n', df);
                const BOOL shadowDraw = d->pso && ((d->pso->names[0] && [d->pso->names[0] containsString:@"Shadow"]) || (d->pso->names[1] && [d->pso->names[1] containsString:@"Shadow"]) || (t->w == t->h && (t->w == 93 || t->w == 137 || t->w == 161 || t->w == 174 || t->w == 249 || t->w == 256)));   // the window shadow: its draws, and every draw into a square target of shadow size
                if (d->pso && (shadowDraw || (d->pso->names[1] && ([d->pso->names[1] hasPrefix:@"ff"] || [d->pso->names[1] hasPrefix:@"fb"] || [d->pso->names[1] hasPrefix:@"fg"] || [d->pso->names[1] hasPrefix:@"path_"] || [d->pso->names[1] containsString:@"blur"] || [d->pso->names[1] hasPrefix:@"glass_"])) || (d->pso->variant[1] && ([d->pso->variant[1] containsString:@"fc_image_function0=0a"] || [d->pso->variant[1] containsString:@"fc_image_function0=0b"] || [d->pso->variant[1] containsString:@"fc_image_function0=a"])))) {
                    // the analytic (border and disc) draws, whole, for an offline replay: <n>_d<k>.bin = u32 magic RND1, u32 vertices, u32 instances, u32 blend, i32 x0 y0 x1 y1, u32 target w h, u32 buffers,
                    // then per buffer u32 stage, u32 index, u32 length, the bytes (at most 32 KB), then per stage (vertex, fragment) u32 count and per binding u32 binding, kind, Metal index, then the vertex attributes and layouts; and the two SPIR-V modules of the pipeline as <n>_d<k>_v.spv and _f.spv
                    char bpath[256]; snprintf(bpath, sizeof(bpath), "%s/%03u_d%lu.bin", g_pd_dir, g_pd_seq, (unsigned long)k);
                    FILE *bf = fopen(bpath, "w");
                    if (bf) {
                        uint32_t nb = 0, hdr[12] = {0x31444e52u, (uint32_t)d->vertexCount, (uint32_t)d->instanceCount, (uint32_t)(d->pso->blend[0].enabled), (uint32_t)x0, (uint32_t)y0, (uint32_t)x1, (uint32_t)y1, (uint32_t)t->w, (uint32_t)t->h, 0, 0};
                        for (int st = 0; st < 2; st++) for (int i = 0; i < RN_MTL_SLOTS; i++) if (d->bufs[st][i] || d->bytesAt[st][i]) nb++;
                        hdr[10] = nb; fwrite(hdr, 4, 12, bf);
                        for (int st = 0; st < 2; st++) for (int i = 0; i < RN_MTL_SLOTS; i++) {
                            const uint8_t *bp = NULL; NSUInteger len = 0;
                            if (d->bufs[st][i]) { bp = rn_bufp(d->bufs[st][i]->b, d->offs[st][i]); len = d->bufs[st][i]->len - d->offs[st][i]; }
                            else if (d->bytesAt[st][i]) { bp = d->bytesAt[st][i].bytes; len = d->bytesAt[st][i].length; }
                            if (!bp) continue;
                            if (len > 32768) len = 32768;
                            uint32_t h3[3] = {(uint32_t)st, (uint32_t)i, (uint32_t)len}; fwrite(h3, 4, 3, bf); fwrite(bp, 1, len, bf);
                        }
                        for (int s2 = 0; s2 < 2; s2++) {    // the bindings of each stage: u32 count, then per binding u32 descriptor binding, kind (RN_VK_*), Metal index
                            uint32_t cnt = d->pso->n[s2]; fwrite(&cnt, 4, 1, bf);
                            for (unsigned q = 0; q < cnt; q++) { uint32_t h3[3] = {d->pso->binds[s2][q].binding, d->pso->binds[s2][q].kind, d->pso->mi[s2][q]}; fwrite(h3, 4, 3, bf); }
                        }
                        { uint32_t cnt = d->pso->nvattr; fwrite(&cnt, 4, 1, bf);       // the vertex input: u32 count, per attribute u32 location, binding, format (VkFormat), offset; then u32 count, per layout u32 binding, stride, per instance
                          for (unsigned q = 0; q < cnt; q++) { uint32_t h4[4] = {d->pso->vattr[q].location, d->pso->vattr[q].binding, d->pso->vattr[q].format, d->pso->vattr[q].offset}; fwrite(h4, 4, 4, bf); }
                          cnt = d->pso->nvlayout; fwrite(&cnt, 4, 1, bf);
                          for (unsigned q = 0; q < cnt; q++) { uint32_t h3[3] = {d->pso->vlayout[q].binding, d->pso->vlayout[q].stride, d->pso->vlayout[q].per_instance}; fwrite(h3, 4, 3, bf); } }
                        { double vp[6] = {d->hasViewport ? d->viewport[0] : 0, d->hasViewport ? d->viewport[1] : 0, d->hasViewport ? d->viewport[2] : (double)t->w, d->hasViewport ? d->viewport[3] : (double)t->h, d->hasViewport ? d->viewport[4] : 0, d->hasViewport ? d->viewport[5] : 1};
                          uint32_t sc[4] = {d->hasScissor ? (uint32_t)d->scissor[0] : 0, d->hasScissor ? (uint32_t)d->scissor[1] : 0, d->hasScissor ? (uint32_t)d->scissor[2] : (uint32_t)t->w, d->hasScissor ? (uint32_t)d->scissor[3] : (uint32_t)t->h};
                          const rn_vk_blend *bl = &d->pso->blend[0];
                          uint32_t st[12] = {(uint32_t)bl->enabled, bl->src_rgb, bl->dst_rgb, bl->op_rgb, bl->src_a, bl->dst_a, bl->op_a, bl->write_mask, (uint32_t)d->prim, (uint32_t)d->cull, (uint32_t)d->clockwise, 0};
                          fwrite(vp, 8, 6, bf); fwrite(sc, 4, 4, bf); fwrite(st, 4, 12, bf); }       // the state of the draw: viewport (6 doubles), scissor (4 u32), then blend enabled, src rgb, dst rgb, op rgb, src a, dst a, op a, write mask, primitive, cull, clockwise, 0
                        {   // the indexing: u32 indexed (0 or 1), u32 32-bit indices, i32 base vertex, u32 first vertex, u32 index bytes (at most 64 KB), the index bytes (vertices is then the index count)
                            uint32_t ix[5] = {d->indexBuf ? 1u : 0u, d->index32 ? 1u : 0u, (uint32_t)d->baseVertex, (uint32_t)d->vertexStart, 0};
                            NSUInteger ilen = d->indexBuf ? (NSUInteger)d->vertexCount * (d->index32 ? 4 : 2) : 0;
                            if (d->indexBuf && d->indexOffset + ilen > d->indexBuf->len) ilen = d->indexBuf->len > d->indexOffset ? d->indexBuf->len - d->indexOffset : 0;
                            if (ilen > 65536) ilen = 65536;
                            ix[4] = (uint32_t)ilen; fwrite(ix, 4, 5, bf);
                            if (ilen && rn_bufp(d->indexBuf->b, 0)) fwrite(rn_bufp(d->indexBuf->b, d->indexOffset), 1, ilen, bf);
                        }
                        fclose(bf); chmod(bpath, 0644);
                    }
                    for (int s2 = 0; s2 < 2; s2++) if (d->pso->spv[s2]) {
                        char sp[256]; snprintf(sp, sizeof(sp), "%s/%03u_d%lu_%c.spv", g_pd_dir, g_pd_seq, (unsigned long)k, s2 ? 'f' : 'v');
                        [d->pso->spv[s2] writeToFile:[NSString stringWithUTF8String:sp] atomically:NO]; chmod(sp, 0644);
                    }
                    // the textures the draw binds, as raw bytes (at most 1 MB each): <n>_d<k>_t<stage><index>_<w>x<h>_pf<format>.raw is the host copy the card is given (w * h * texel bytes) and, for a texture over an
                    // IOSurface, ..._surf.raw is the surface's own bytes (rows are the surface's pitch apart: the pitch is in the name). Compare the two to see whether the upload changed anything.
                    for (int st = 0; st < 2; st++) for (int i = 0; i < RN_MTL_SLOTS; i++) {
                        RedNaviMTLTexture *tx = d->texs[st][i];
                        if (!tx || !tx->img || tx->d > 1 || !shadowDraw) continue;   // the shadow draws only
                        const size_t nbt = (size_t)tx->w * tx->h * tx->texel;
                        if (!nbt || nbt > (1u << 20)) continue;
                        const uint8_t *hp = rn_vk_image_staging(tx->img);
                        char tp[256]; snprintf(tp, sizeof(tp), "%s/%03u_d%lu_t%c%d_%lux%lu_pf%lu.raw", g_pd_dir, g_pd_seq, (unsigned long)k, st ? 'f' : 'v', i, (unsigned long)tx->w, (unsigned long)tx->h, (unsigned long)tx->pf);
                        if (hp) { FILE *tf = fopen(tp, "w"); if (tf) { fwrite(hp, 1, nbt, tf); fclose(tf); chmod(tp, 0644); } }
                        if (tx->surf && IOSurfaceGetPlaneCount(tx->surf) == 0 && IOSurfaceLock(tx->surf, kIOSurfaceLockReadOnly, NULL) == kIOReturnSuccess) {
                            const size_t pitch = IOSurfaceGetBytesPerRow(tx->surf), sh = IOSurfaceGetHeight(tx->surf);
                            snprintf(tp, sizeof(tp), "%s/%03u_d%lu_t%c%d_%lux%lu_pf%lu_pitch%lu_surf.raw", g_pd_dir, g_pd_seq, (unsigned long)k, st ? 'f' : 'v', i, (unsigned long)tx->w, (unsigned long)tx->h, (unsigned long)tx->pf, (unsigned long)pitch);
                            if (pitch * sh <= (1u << 20)) { FILE *tf = fopen(tp, "w"); if (tf) { fwrite(IOSurfaceGetBaseAddress(tx->surf), 1, pitch * sh, tf); fclose(tf); chmod(tp, 0644); } }
                            IOSurfaceUnlock(tx->surf, kIOSurfaceLockReadOnly, NULL);
                        }
                    }
                }
                if (k < 8 || d->vertexCount > 6) {      // what is bound at each buffer index of the first draws: setBytes data or a client buffer, the first 64 bytes as floats and the size
                    // the first six draws are dumped in full (the six vertices of a quad with their stride), the others as 16 floats
                    for (int st = 0; st < 2; st++) for (int i = 0; i < RN_MTL_SLOTS; i++) {
                        const uint8_t *bp = NULL; NSUInteger len = 0;
                        if (d->bufs[st][i]) { bp = rn_bufp(d->bufs[st][i]->b, d->offs[st][i]); len = d->bufs[st][i]->len - d->offs[st][i]; }
                        else if (d->bytesAt[st][i]) { bp = d->bytesAt[st][i].bytes; len = d->bytesAt[st][i].length; }
                        if (!bp) continue;
                        fprintf(df, "      %c%d %s %lu bytes:", st ? 'f' : 'v', i, d->bufs[st][i] ? "buffer" : "bytes", (unsigned long)len);
                        for (NSUInteger j = 0; j < (k < 6 ? 96 : 16) && (j + 1) * 4 <= len; j++) { float fv; memcpy(&fv, bp + 4 * j, 4); fprintf(df, " %g", fv); }
                        fputc('\n', df);
                    }
                }
            }
            fclose(df); chmod(dpath, 0644);
        }
    }
    {   // textures the pass sampled, read back from the card and compared with the host copy they came from: <dir>/verify.txt (mismatches, and one summary line per pass)
        RedNaviMTLTexture *seen[96]; unsigned ns = 0, checked = 0, bad = 0, skipped = 0;
        char vpath[256]; snprintf(vpath, sizeof(vpath), "%s/verify.txt", g_pd_dir);
        FILE *vf = fopen(vpath, "a");
        for (NSUInteger k = 0; k < nd && vf; k++) {
            RNDraw *d = rp->draws[k];
            for (int st = 0; st < 2; st++) for (int i = 0; i < RN_MTL_SLOTS; i++) {
                RedNaviMTLTexture *tx = d->texs[st][i];
                if (!tx || !tx->img || tx == t) continue;
                BOOL dup = NO; for (unsigned q = 0; q < ns; q++) if (seen[q] == tx) dup = YES;
                if (dup || ns >= 96) continue;
                seen[ns++] = tx;
                size_t nd_ = 0, first = 0;
                uint8_t *hc = NULL, *cc = NULL;
                if (rn_vk_image_verify(rn_vk_shared(), tx->img, &nd_, &first, &hc, &cc)) { skipped++; continue; }
                checked++;
                if (nd_) { bad++; fprintf(vf, "pass %03u draw %lu %c%d %lux%lu pf%lu surf %u: %lu bytes differ, first at byte %lu\n", g_pd_seq, (unsigned long)k, st ? 'f' : 'v', i, (unsigned long)tx->w, (unsigned long)tx->h, (unsigned long)tx->pf, tx->surf ? (unsigned)IOSurfaceGetID(tx->surf) : 0u, (unsigned long)nd_, (unsigned long)first);
                    if (hc && cc) {   // where: per row the count of bytes that differ and the first and last column, then the first 32 differing bytes (host copy, card), and how the texture was made
                        fprintf(vf, "    made over %s; %u bytes per texel\n", tx->srcBuf ? "a buffer" : (tx->srcRaw ? "client memory" : "replaceRegion/blit"), tx->texel);
                        for (NSUInteger y = 0; y < tx->h; y++) { unsigned cnt = 0; long c0 = -1, c1 = -1; for (NSUInteger x = 0; x < tx->w * tx->texel; x++) if (hc[y * tx->w * tx->texel + x] != cc[y * tx->w * tx->texel + x]) { cnt++; if (c0 < 0) c0 = (long)x; c1 = (long)x; } if (cnt) fprintf(vf, "    row %lu: %u differ, columns %ld..%ld\n", (unsigned long)y, cnt, c0, c1); }
                        if (tx->srcBuf || tx->srcRaw) {   // who is behind: the caller's memory now, against the host copy and against the card's copy
                            const uint8_t *csrc = tx->srcBuf ? (const uint8_t *)[(id<MTLBuffer>)tx->srcBuf contents] + tx->srcOff : tx->srcRaw;
                            unsigned long okRows = 0, eqHost = 0, eqCard = 0; uint8_t row[4096];
                            for (NSUInteger y = 0; y < tx->h && tx->w * tx->texel <= sizeof(row); y++) {
                                if (!rn_copy_from_caller(row, csrc + y * tx->srcBpr, tx->w * tx->texel)) continue;
                                okRows++;
                                if (!memcmp(row, hc + y * tx->w * tx->texel, tx->w * tx->texel)) eqHost++;
                                if (!memcmp(row, cc + y * tx->w * tx->texel, tx->w * tx->texel)) eqCard++;
                            }
                            fprintf(vf, "    caller's memory now: %lu rows read, %lu equal the host copy, %lu equal the card's copy (of %lu rows)\n", okRows, eqHost, eqCard, (unsigned long)tx->h);
                        }
                        {   // the host copy when the upload was recorded and when it was submitted, against the card's copy and the host copy now
                            const uint8_t *rec, *sb, *af; const size_t nb = (size_t)tx->w * tx->h * tx->texel;
                            if (!rn_vk_image_hist(tx->img, &rec, &sb, &af) && af) fprintf(vf, "    card copy right after the upload: %s the host copy now, %s the card's copy now\n", !memcmp(af, hc, nb) ? "equals" : "differs from", !memcmp(af, cc, nb) ? "equals" : "differs from");
                            if (!rn_vk_image_hist(tx->img, &rec, &sb, &af))
                                fprintf(vf, "    at the last upload: recorded copy %s the host copy now and %s the card's copy; copy at submit %s the host copy now and %s the card's copy\n", !memcmp(rec, hc, nb) ? "equals" : "differs from", !memcmp(rec, cc, nb) ? "equals" : "differs from", !memcmp(sb, hc, nb) ? "equals" : "differs from", !memcmp(sb, cc, nb) ? "equals" : "differs from");
                            else fprintf(vf, "    no upload recorded during the capture for this image\n");
                        }
                        {   // does the card's copy equal the host copy of another texture of this pass (aliasing), or share its VkImage?
                            const size_t nb = (size_t)tx->w * tx->h * tx->texel;
                            for (unsigned q = 0; q < ns; q++) {
                                RedNaviMTLTexture *o = seen[q];
                                if (o == tx) continue;
                                if (o->img == tx->img) fprintf(vf, "    shares the image with another texture of this pass: %lux%lu pf%lu\n", (unsigned long)o->w, (unsigned long)o->h, (unsigned long)o->pf);
                                if ((size_t)o->w * o->h * o->texel == nb && rn_vk_image_staging(o->img) && !memcmp(rn_vk_image_staging(o->img), cc, nb)) fprintf(vf, "    card copy equals the host copy of another texture: %lux%lu pf%lu\n", (unsigned long)o->w, (unsigned long)o->h, (unsigned long)o->pf);
                            }
                        }
                        rn_tex_pair_png(g_pd_seq, (unsigned)k, (uint32_t)tx->w, (uint32_t)tx->h, tx->texel, hc, cc);
                        unsigned shown = 0; for (size_t q = 0; q < (size_t)tx->w * tx->h * tx->texel && shown < 32; q++) if (hc[q] != cc[q]) { fprintf(vf, "    byte %lu: host %02x card %02x\n", (unsigned long)q, hc[q], cc[q]); shown++; }
                    }
                }
                free(hc); free(cc);
            }
        }
        if (vf) { fprintf(vf, "pass %03u: %u textures, %u compared, %u differ, %u not compared\n", g_pd_seq, ns, checked, bad, skipped); fclose(vf); chmod(vpath, 0644); }
    }
    g_pd_seq++; g_pd_left--;
}
// The bytes of an IOSurface as the plug-in reads them in syncFromSurface (BGRA8 only), as <dir>/src_<surface id>_<n>.png, at most 60 per capture and only while a capture is running (g_pd_left).
// Pass <n> of the same surface is then compared with the last src_ file written before it: a glitch already in the source is not made by the card.
static void rn_srcdump(IOSurfaceRef surf, const uint8_t *src, size_t pitch, size_t w, size_t h) {
    static unsigned done, doneBig; static int dirpid;
    if (g_pd_left <= 0 || !g_pd_dir[0]) return;
    if (dirpid != (int)getpid()) { dirpid = (int)getpid(); done = 0; doneBig = 0; }
    const OSType fmt = IOSurfaceGetPixelFormat(surf);
    if (fmt != 'BGRA') return;
    uint8_t *px = malloc(w * h * 4);
    if (!px) return;
    for (size_t y = 0; y < h; y++) for (size_t x = 0; x < w; x++) { const uint8_t *s = src + y * pitch + x * 4; uint8_t *d = px + (y * w + x) * 4; d[0] = s[2]; d[1] = s[1]; d[2] = s[0]; d[3] = 255; }
    // The src_ PNG is written for at most 60 sources (and not for the big full-screen ones); the bytes are always kept for rn_cmpdump, so a window surface that is read late in a capture is still compared.
    // Window-sized sources (over 0.6 M pixels: an app window) have a budget of their own, 24 per process, so the ring surfaces of full-screen size cannot use up the 60.
    const BOOL big = w * h > 600000;
    if ((big ? doneBig < 24 : done < 60) && w * h <= 9000000) {
        char path[256]; snprintf(path, sizeof(path), "%s/src_%u_%02u_p%03u.png", g_pd_dir, (unsigned)IOSurfaceGetID(surf), big ? 100 + doneBig++ : done++, g_pd_seq);
        CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
        CGDataProviderRef dp = CGDataProviderCreateWithData(NULL, px, w * h * 4, NULL);
        CGImageRef im = CGImageCreate(w, h, 8, 32, w * 4, cs, kCGImageAlphaNoneSkipLast | kCGBitmapByteOrderDefault, dp, NULL, false, kCGRenderingIntentDefault);
        CFURLRef url = CFURLCreateFromFileSystemRepresentation(NULL, (const UInt8 *)path, strlen(path), false);
        CGImageDestinationRef dst = im ? CGImageDestinationCreateWithURL(url, CFSTR("public.png"), 1, NULL) : NULL;
        if (dst) { CGImageDestinationAddImage(dst, im, NULL); CGImageDestinationFinalize(dst); CFRelease(dst); chmod(path, 0644); }
        CFRelease(url); if (im) CGImageRelease(im); CGDataProviderRelease(dp); CGColorSpaceRelease(cs);
    }
    // keep the surface's bytes (RGBA, rows packed) for rn_cmpdump: the cache holds the last source of up to 8 surfaces
    {
        int slot = -1;
        pthread_mutex_lock(&g_src_lock);
        for (int i = 0; i < 8; i++) if (g_src_cache[i].id == (unsigned)IOSurfaceGetID(surf)) { slot = i; break; }
        if (slot < 0) { slot = (int)(g_src_next++ % 8); }
        free(g_src_cache[slot].px);
        g_src_cache[slot].px = px; g_src_cache[slot].id = (unsigned)IOSurfaceGetID(surf); g_src_cache[slot].w = w; g_src_cache[slot].h = h;
        g_src_cache[slot].pitch = pitch; g_src_cache[slot].compared = NO;
        pthread_mutex_unlock(&g_src_lock);
    }
}

// Side by side: the first render pass into a surface that rn_srcdump saw is compared with the bytes of that surface as the CPU had them just before (IOSurface locked read-only, rows read at
// IOSurfaceGetBytesPerRow, the padding of a row never looked at). Written as <dir>/cmp_<surface id>_p<pass>.png: source | card after the pass | red where they differ, and a line in
// <dir>/cmp.txt: texels that differ, the first and last row with a difference, how many rows differ over more than half of their width, and the longest run of such rows. A pass that loads the
// surface and draws two rectangles (what a window's first pass is) should leave most texels equal: horizontal dark bands then show as full-width rows of differences, either already
// in the source (the CPU side of the upload) or only after the pass (the card).
static void rn_cmpdump_body(IOSurfaceRef surf, size_t w, size_t h, const uint8_t *gpu, unsigned seq);
static void rn_cmpdump(IOSurfaceRef surf, size_t w, size_t h, const uint8_t *gpu, unsigned seq) {
    pthread_mutex_lock(&g_src_lock); rn_cmpdump_body(surf, w, h, gpu, seq); pthread_mutex_unlock(&g_src_lock);
}
static void rn_cmpdump_body(IOSurfaceRef surf, size_t w, size_t h, const uint8_t *gpu, unsigned seq) {
    const unsigned id = (unsigned)IOSurfaceGetID(surf);
    int slot = -1;
    for (int i = 0; i < 8; i++) if (g_src_cache[i].id == id && g_src_cache[i].px) { slot = i; break; }
    if (slot < 0 || g_src_cache[slot].compared || g_src_cache[slot].w != w || g_src_cache[slot].h != h) return;
    g_src_cache[slot].compared = YES;
    if (w * h > 1500000) return; // a full-screen pass rewrites the whole surface: the comparison says nothing there
    const uint8_t *sp = g_src_cache[slot].px;
    const BOOL three = w * 3 <= 16384;
    const size_t ow = w * (three ? 3 : 2);
    uint8_t *out = malloc(ow * h * 4);
    if (!out) return;
    unsigned long diff = 0, bandRows = 0, runLen = 0, maxRun = 0; long firstRow = -1, lastRow = -1;
    for (size_t y = 0; y < h; y++) {
        unsigned long rowDiff = 0;
        for (size_t x = 0; x < w; x++) {
            const uint8_t *a = sp + (y * w + x) * 4, *b = gpu + (y * w + x) * 4;
            uint8_t *o = out + (y * ow + x) * 4, *o2 = out + (y * ow + w + x) * 4;
            memcpy(o, a, 4); memcpy(o2, b, 4);
            const BOOL ne = a[0] != b[0] || a[1] != b[1] || a[2] != b[2];
            if (ne) rowDiff++;
            if (three) { uint8_t *o3 = out + (y * ow + 2 * w + x) * 4; o3[0] = ne ? 255 : 0; o3[1] = 0; o3[2] = 0; o3[3] = 255; }
        }
        diff += rowDiff;
        if (rowDiff) { if (firstRow < 0) firstRow = (long)y; lastRow = (long)y; }
        if (rowDiff * 2 > w) { bandRows++; runLen++; if (runLen > maxRun) maxRun = runLen; } else runLen = 0;
    }
    char path[256]; snprintf(path, sizeof(path), "%s/cmp_%u_p%03u.png", g_pd_dir, id, seq);
    CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
    CGDataProviderRef dp = CGDataProviderCreateWithData(NULL, out, ow * h * 4, NULL);
    CGImageRef im = CGImageCreate(ow, h, 8, 32, ow * 4, cs, kCGImageAlphaNoneSkipLast | kCGBitmapByteOrderDefault, dp, NULL, false, kCGRenderingIntentDefault);
    CFURLRef url = CFURLCreateFromFileSystemRepresentation(NULL, (const UInt8 *)path, strlen(path), false);
    CGImageDestinationRef dst = im ? CGImageDestinationCreateWithURL(url, CFSTR("public.png"), 1, NULL) : NULL;
    if (dst) { CGImageDestinationAddImage(dst, im, NULL); CGImageDestinationFinalize(dst); CFRelease(dst); chmod(path, 0644); }
    CFRelease(url); if (im) CGImageRelease(im); CGDataProviderRelease(dp); CGColorSpaceRelease(cs);
    free(out);
    char cpath[256]; snprintf(cpath, sizeof(cpath), "%s/cmp.txt", g_pd_dir);
    FILE *f = fopen(cpath, "a");
    if (f) {
        fprintf(f, "surf %u pass %03u %lux%lu (source pitch %lu bytes, packed %lu): %lu texels differ, rows %ld..%ld, %lu rows differ over more than half their width (longest run %lu)\n",
                id, seq, (unsigned long)w, (unsigned long)h, (unsigned long)g_src_cache[slot].pitch, (unsigned long)(w * 4), diff, firstRow, lastRow, bandRows, maxRun);
        fclose(f); chmod(cpath, 0644);
    }
}

// Trace aid (only with /Users/Shared/rednavi-trace): the picture a big render pass left in its IOSurface, as /private/var/tmp/rednavi-trace-<n>.png, at most one every three seconds.
static void rn_trace_dump(RedNaviMTLTexture *t, unsigned draws) {
    static uint64_t last; static unsigned seq;
    const uint64_t now = mach_absolute_time();
    static mach_timebase_info_data_t tb; if (!tb.denom) mach_timebase_info(&tb);
    if (last && (now - last) * tb.numer / tb.denom < 3000000000ull) return;
    if (!t->surf || draws < 20 || t->pf != MTLPixelFormatBGRA8Unorm) return;
    last = now;
    if (IOSurfaceLock(t->surf, kIOSurfaceLockReadOnly, NULL) != kIOReturnSuccess) return;
    const size_t pitch = IOSurfaceGetBytesPerRow(t->surf);
    CGColorSpaceRef cs = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    CGContextRef cg = CGBitmapContextCreate(IOSurfaceGetBaseAddress(t->surf), t->w, t->h, 8, pitch, cs, kCGImageAlphaNoneSkipFirst | kCGBitmapByteOrder32Little);
    CGImageRef img = cg ? CGBitmapContextCreateImage(cg) : NULL;
    if (img) {
        char path[128]; snprintf(path, sizeof(path), "/private/var/tmp/rednavi-trace-%u.png", seq++ % 8);
        CFURLRef url = CFURLCreateFromFileSystemRepresentation(NULL, (const UInt8 *)path, strlen(path), false);
        CGImageDestinationRef dst = CGImageDestinationCreateWithURL(url, CFSTR("public.png"), 1, NULL);
        if (dst) { CGImageDestinationAddImage(dst, img, NULL); CGImageDestinationFinalize(dst); CFRelease(dst); chmod(path, 0644); }
        CFRelease(url); CGImageRelease(img);
        rn_log("trace: wrote %s (%lux%lu, %u draws)", path, (unsigned long)t->w, (unsigned long)t->h, draws);
    }
    if (cg) CGContextRelease(cg);
    CGColorSpaceRelease(cs);
    IOSurfaceUnlock(t->surf, kIOSurfaceLockReadOnly, NULL);
}

// Direct scanout (doc: the PCIe link carries about 6.4 GB/s each way, measured 2026-11-08, and a compositor pass with its surfaces in system memory took 3 to 5 ms): the render
// passes into CoreDisplay's scanout surfaces are redirected to an image over the display's own VRAM surface (display surface 0, mapped by the bridge), so the GPU writes locally,
// and the accelerator's display pipe, told by RN_PRESENT_FRAME_DONE, does not copy the IOSurface into the scanout. File /Users/Shared/rednavi-nodirectscan turns it off.
// The display surfaces as images, one set per mode size, made when a size is first drawn and kept: the mode can change while the process runs.
static pthread_mutex_t g_stage_mu = PTHREAD_MUTEX_INITIALIZER;
static int (*rn_present_fn(rn_vk *vk))(uint32_t, int) {
    static int (*fn)(uint32_t, int); static dispatch_once_t once;
    dispatch_once(&once, ^{ fn = vk ? rn_vk_symbol(vk, "rn_bridge_present") : NULL; });
    return fn;
}
static void rn_stage_id_locked(int (*present)(uint32_t, int), uint32_t id) {
    static uint32_t last = ~0u;
    if (id != last) { present(0xFFFD0000u | (id & 0xFFFF), 0); present(0xFFFC0000u | (id >> 16), 0); last = id; }
}
// Ask the kernel (RN_PRESENT_QUERY_HEAD) which display head owns IOSurface `surfId` (recorded by RedNaviAccel2::performTransaction).
// Short TTL (4 ms) keeps multiple queries within one frame zero-cost while immediately following IOSurfaceID recycling across heads
// (e.g. LoginWindow -> desktop or display reconfiguration when both heads share the same resolution).
static int rn_query_surf_head(rn_vk *vk, uint32_t surfId) {
    if (!surfId) return -1;
    typedef struct { uint32_t id; int8_t head; uint64_t ts; } RNSurfHead;
    static RNSurfHead cache[64]; static unsigned nextSlot;
    static mach_timebase_info_data_t tb;
    int (*present)(uint32_t, int) = rn_present_fn(vk);
    if (!present) return -1;
    pthread_mutex_lock(&g_stage_mu);
    if (!tb.denom) mach_timebase_info(&tb);
    const uint64_t now = mach_absolute_time();
    int found = -1;
    for (unsigned i = 0; i < 64; i++) {
        if (cache[i].id == surfId) {
            found = (int)i;
            if ((now - cache[i].ts) * tb.numer / tb.denom < 4000000ull) {
                int hd = cache[i].head;
                pthread_mutex_unlock(&g_stage_mu);
                return hd;
            }
            break;
        }
    }
    rn_stage_id_locked(present, surfId);
    int hd = present(0xFFFF0300u, 0);
    if (hd == 0 || hd == 1) {
        const unsigned slot = found >= 0 ? (unsigned)found : (nextSlot++ & 63u);
        cache[slot] = (RNSurfHead){surfId, (int8_t)hd, now};
    } else {
        if (found >= 0) cache[found].id = 0;
        hd = -1;
    }
    pthread_mutex_unlock(&g_stage_mu);
    return hd;
}

// Distinguish true CoreDisplay scanout ring surfaces (presented by RedNaviAccel2::performTransaction) from intermediate
// WindowServer compositor surfaces that also carry IOSurfaceName="CoreDisplay Scanout". Allow the first 2 frames of any
// new surface through so brand-new scanout rings display immediately and record their head; if performTransaction still
// has never presented scanId on head after 2 frames, skip scanout lease/blit to halve blit bandwidth and prevent evicting
// committed real frames from the 3-slot scanout ring.
static BOOL rn_surf_should_present(rn_vk *vk, uint32_t scanId, unsigned head) {
    if (!scanId || head >= 2u) return YES;
    const int kh = rn_query_surf_head(vk, scanId);
    typedef struct { uint32_t id; uint8_t head; uint8_t misses; } RNUnpres;
    static RNUnpres tab[32]; static unsigned nextSlot; static os_unfair_lock mu = OS_UNFAIR_LOCK_INIT;
    os_unfair_lock_lock(&mu);
    int found = -1;
    for (int i = 0; i < 32; i++) if (tab[i].id == scanId && tab[i].head == head) { found = i; break; }
    if (kh == (int)head) {
        if (found >= 0) tab[found].id = 0;
        os_unfair_lock_unlock(&mu);
        return YES;
    }
    if (found < 0) {
        found = (int)(nextSlot++ & 31u);
        tab[found] = (RNUnpres){scanId, (uint8_t)head, 0};
    }
    if (tab[found].misses < 8) tab[found].misses++;
    const BOOL allow = tab[found].misses <= 2;
    os_unfair_lock_unlock(&mu);
    return allow;
}

typedef struct { size_t w, h; unsigned n, head; rn_vk_image *img[3]; } RNScanSet;
static RNScanSet *rn_scan_set(rn_vk *vk, uint32_t surfId, size_t w, size_t h) {
    static RNScanSet sets[32]; static unsigned count; static RNScanSet *cur0, *cur1; static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER; static dispatch_once_t once;
    static int (*scan)(uint32_t, uint32_t *, uint32_t *, uint32_t *, void **, size_t *); static int (*info)(uint32_t *, uint32_t *, uint32_t *, uint32_t *); static int fmt;
    dispatch_once(&once, ^{
        if (access("/Users/Shared/rednavi-nodirectscan", F_OK) == 0) { rn_log("direct scanout: turned off by /Users/Shared/rednavi-nodirectscan"); return; }
        scan = rn_vk_symbol(vk, "rn_bridge_scanout"); info = rn_vk_symbol(vk, "rn_bridge_scanout_info"); fmt = rn_vk_format_of(MTLPixelFormatBGRA8Unorm);
        if (!scan || !info) rn_log("direct scanout: rn_bridge_scanout not found in the Vulkan driver");
    });
    if (!scan || !info || !fmt) return NULL;
    static bool p1Have; static uint32_t p1W, p1H; static uint64_t p1NegTs; static mach_timebase_info_data_t p1Tb;
    pthread_mutex_lock(&mu);
    RNScanSet *r = NULL;
    uint32_t bw0 = 0, bh0 = 0, bp0 = 0, n0 = 0;
    const bool have0 = (info(&bw0, &bh0, &bp0, &n0) == 0 && bp0 >= bw0 * 4 && bw0 && bh0);
    const bool match0 = have0 && bw0 == w && bh0 == h;
    uint32_t bw1 = 0, bh1 = 0, bp1 = 0; void *cpu1 = NULL; size_t len1 = 0;
    bool match1 = (cur1 && cur1->w == w && cur1->h == h) || (p1Have && p1W == w && p1H == h);
    if (!cur1 && !p1Have) {
        if (!p1Tb.denom) mach_timebase_info(&p1Tb);
        const uint64_t now = mach_absolute_time();
        if (!p1NegTs || (now - p1NegTs) * p1Tb.numer / p1Tb.denom >= 500000000ull) {
            if (scan(3, &bw1, &bh1, &bp1, &cpu1, &len1) == 0 && cpu1 && bw1 && bh1 && bp1 >= bw1 * 4) {
                p1Have = true; p1W = bw1; p1H = bh1;
                if (bw1 == w && bh1 == h) match1 = true;
            } else {
                p1NegTs = now;
            }
        }
    }
    int targetHead = -1;
    if (match0 && !match1) targetHead = 0;
    else if (match1 && !match0) targetHead = 1;
    else if (match0 && match1) {
        // Both heads share identical (w, h): disambiguate via kernel surfHead table without holding mu across g_stage_mu.
        pthread_mutex_unlock(&mu);
        const int knownHead = surfId ? rn_query_surf_head(vk, surfId) : -1;
        pthread_mutex_lock(&mu);
        targetHead = (knownHead == 0 || knownHead == 1) ? knownHead : -1;
    }
    // If both heads share identical (w, h) and this IOSurfaceID has not yet been presented by RedNaviAccel2,
    // skip direct scanout for this single first frame so performTransaction records surfId -> head; frame 2+ hits knownHead.

    if (targetHead == 0) {
        if (cur0 && cur0->w == w && cur0->h == h && cur0->n == (n0 > 3 ? 3 : n0)) r = cur0;
        for (unsigned i = 0; i < count && !r; i++) if (sets[i].head == 0 && sets[i].w == w && sets[i].h == h && sets[i].n == (n0 > 3 ? 3 : n0)) r = &sets[i];
        if (!r && count < 32) {
            r = &sets[count++]; r->w = w; r->h = h; r->head = 0; r->n = 0;
            for (unsigned i = 0; i < n0 && i < 3; i++) {
                uint32_t sw = 0, sh = 0, sp = 0; void *cpu = NULL; size_t len = 0;
                if (scan(i, &sw, &sh, &sp, &cpu, &len) || !cpu || sw != w || sh != h || !(r->img[i] = rn_vk_image_from_host(vk, fmt, sw, sh, cpu, sp, len))) { rn_log("direct scanout: display surface %u not usable at %zux%zu", i, w, h); break; }
                r->n++;
            }
            if (r->n) rn_log("direct scanout: rendering CoreDisplay's passes into %u display surfaces of %zux%zu (pipe 0)", r->n, w, h);
        }
        if (r) cur0 = r;
    } else if (targetHead == 1) {
        if (cur1 && cur1->w == w && cur1->h == h) r = cur1;
        for (unsigned i = 0; i < count && !r; i++) if (sets[i].head == 1 && sets[i].w == w && sets[i].h == h) r = &sets[i];
        if (!r && count < 32) {
            if (!cpu1) (void)scan(3, &bw1, &bh1, &bp1, &cpu1, &len1);
            if (cpu1 && bw1 == w && bh1 == h && bp1 >= bw1 * 4) {
                r = &sets[count++]; r->w = w; r->h = h; r->head = 1; r->n = 0;
                if ((r->img[0] = rn_vk_image_from_host(vk, fmt, bw1, bh1, cpu1, bp1, len1))) {
                    r->n = 1;
                    for (unsigned i = 1; i < 3; i++) {
                        uint32_t sw = 0, sh = 0, sp = 0; void *cpu = NULL; size_t len = 0;
                        if (scan(3u + i, &sw, &sh, &sp, &cpu, &len) || !cpu || sw != w || sh != h || !(r->img[i] = rn_vk_image_from_host(vk, fmt, sw, sh, cpu, sp, len))) break;
                        r->n++;
                    }
                    rn_log("direct scanout: rendering CoreDisplay's passes into %u display surface(s) of %zux%zu (pipe 1)", r->n, w, h);
                } else {
                    rn_log("direct scanout: Pipe 1 display surface not usable at %zux%zu", w, h);
                }
            }
        }
        if (r) cur1 = r;
    }
    pthread_mutex_unlock(&mu);
    return r && r->n ? r : NULL;
}
static rn_vk_image *rn_scanout_image(rn_vk *vk, uint32_t surfId, size_t w, size_t h) { RNScanSet *s = rn_scan_set(vk, surfId, w, h); return s ? s->img[0] : NULL; }
// The card's own copy of a CoreDisplay scanout surface (device memory), one per IOSurface and not per texture: CoreDisplay makes a new MTLTexture over the same ring surface
// for each frame and draws only the changed part into it, so the contents have to outlive the texture object.
// Glitch locator (with /Users/Shared/rednavi-scandump): the last passes into display surfaces, one record per draw (shaders, the rectangle it covers, what it samples), kept in a ring.
// When the dump of a finished frame has a block of pure green (what a texture of zeros looks like through a YCbCr conversion, or what uninitialised memory often is), the draws of the
// ring that cover that point are written to the log: either the draw that produced it is named, or nothing recent drew there (the pixels were never redrawn).
typedef struct { uint64_t seq; char vs[48], fs[48]; int x0, y0, x1, y1; unsigned ntex; unsigned tw[3], th[3], tpf[3], tsurf[3]; unsigned instances, vertices; int blend; } RNDrawRec;
static RNDrawRec g_drawring[512]; static unsigned g_drawhead; static uint64_t g_passseq;
static BOOL rn_locator_on(void) { static int on = -1; if (on < 0) on = access("/Users/Shared/rednavi-scandump", F_OK) == 0; return on; }
static void rn_locator_note(RNRenderPass *rp, RedNaviMTLTexture *rt) {
    if (!rn_locator_on() || !rt) return;
    const uint64_t seq = ++g_passseq;
    for (RNDraw *d in rp->draws) {
        RNDrawRec *r = &g_drawring[g_drawhead++ % 512];
        memset(r, 0, sizeof(*r));
        r->seq = seq;
        strlcpy(r->vs, d->pso && d->pso->names[0] ? d->pso->names[0].UTF8String : "-", sizeof(r->vs));
        strlcpy(r->fs, d->pso && d->pso->names[1] ? d->pso->names[1].UTF8String : "-", sizeof(r->fs));
        r->x0 = 0; r->y0 = 0; r->x1 = (int)rt->w; r->y1 = (int)rt->h;
        if (d->hasViewport) { r->x0 = (int)d->viewport[0]; r->y0 = (int)d->viewport[1]; r->x1 = (int)(d->viewport[0] + d->viewport[2]); r->y1 = (int)(d->viewport[1] + d->viewport[3]); }
        if (d->hasScissor) { int sx0 = (int)d->scissor[0], sy0 = (int)d->scissor[1], sx1 = sx0 + (int)d->scissor[2], sy1 = sy0 + (int)d->scissor[3]; if (sx0 > r->x0) r->x0 = sx0; if (sy0 > r->y0) r->y0 = sy0; if (sx1 < r->x1) r->x1 = sx1; if (sy1 < r->y1) r->y1 = sy1; }
        for (int i = 0; i < RN_MTL_SLOTS && r->ntex < 3; i++) { RedNaviMTLTexture *t = d->texs[1][i]; if (!t) continue; r->tw[r->ntex] = (unsigned)t->w; r->th[r->ntex] = (unsigned)t->h; r->tpf[r->ntex] = (unsigned)t->pf; r->tsurf[r->ntex] = t->surf ? (unsigned)IOSurfaceGetID(t->surf) : 0; r->ntex++; }
        r->instances = d->instanceCount; r->vertices = d->vertexCount; r->blend = d->pso ? d->pso->blend[0].enabled : 0;
    }
}
static void rn_locator_find(const uint8_t *px, size_t w, size_t h) {
    int found = 0;
    for (size_t y = 8; y + 8 < h && found < 3; y += 8)
        for (size_t x = 8; x + 8 < w && found < 3; x += 8) {
            int ok = 1;
            for (int dy = 0; dy < 8 && ok; dy += 7) for (int dx = 0; dx < 8 && ok; dx += 7) { const uint8_t *q = px + ((y + dy) * w + x + dx) * 4; ok = q[1] > 200 && q[2] < 90 && q[0] < 90; }
            if (!ok) continue;
            found++;
            rn_log("locator: green block at (%zu,%zu); draws covering it, newest first:", x, y);
            unsigned shown = 0;
            for (unsigned k = 0; k < 512 && shown < 6; k++) {
                RNDrawRec *r = &g_drawring[(g_drawhead - 1 - k) % 512];
                if (!r->seq) break;
                if ((int)x < r->x0 || (int)x >= r->x1 || (int)y < r->y0 || (int)y >= r->y1) continue;
                shown++;
                rn_log("locator:   pass %llu: %s + %s, rect (%d,%d)-(%d,%d), %u vertices x %u instances, blend %d, samples %u: %ux%u/%u surf %u, %ux%u/%u surf %u, %ux%u/%u surf %u", (unsigned long long)r->seq, r->vs, r->fs, r->x0, r->y0, r->x1, r->y1, r->vertices, r->instances, r->blend, r->ntex,
                       r->tw[0], r->th[0], r->tpf[0], r->tsurf[0], r->tw[1], r->th[1], r->tpf[1], r->tsurf[1], r->tw[2], r->th[2], r->tpf[2], r->tsurf[2]);
            }
            if (!shown) rn_log("locator:   no draw of the last %u covers it (never redrawn)", MIN(g_drawhead, 512u));
        }
}
// Trace aid (only with /Users/Shared/rednavi-scandump): the finished frame as the card rendered it (the card copy of the surface, read back with a GPU transfer into host memory;
// reading the display's own VRAM surface through the BAR takes seconds) as /private/var/tmp/rednavi-scan-<n>.png, one every two seconds, eight files in rotation.
static void rn_scan_dump(rn_vk_image *src, size_t w, size_t h) {
    static uint64_t last; static unsigned seq; static int on = -1;
    if (on < 0) on = access("/Users/Shared/rednavi-scandump", F_OK) == 0;
    if (!on || !src) return;
    static mach_timebase_info_data_t tb; if (!tb.denom) mach_timebase_info(&tb);
    const uint64_t now = mach_absolute_time();
    if (last && (now - last) * tb.numer / tb.denom < 2000000000ull) return;
    last = now;
    const size_t pitch = w * 4;
    uint8_t *copy = malloc(pitch * h);
    if (!copy) return;
    memcpy(copy, rn_vk_image_staging(src), pitch * h);
    rn_locator_find(copy, w, h);
    CGColorSpaceRef cs = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    CGContextRef cg = CGBitmapContextCreate(copy, w, h, 8, pitch, cs, kCGImageAlphaNoneSkipFirst | kCGBitmapByteOrder32Little);
    CGImageRef img = cg ? CGBitmapContextCreateImage(cg) : NULL;
    if (img) {
        char path[128]; snprintf(path, sizeof(path), "/private/var/tmp/rednavi-scan-%u.png", seq++ % 8);
        CFURLRef url = CFURLCreateFromFileSystemRepresentation(NULL, (const UInt8 *)path, strlen(path), false);
        CGImageDestinationRef dst = CGImageDestinationCreateWithURL(url, CFSTR("public.png"), 1, NULL);
        if (dst) { CGImageDestinationAddImage(dst, img, NULL); CGImageDestinationFinalize(dst); CFRelease(dst); chmod(path, 0644); }
        CFRelease(url); CGImageRelease(img);
    }
    if (cg) CGContextRelease(cg);
    CGColorSpaceRelease(cs);
    free(copy);
}
// A texture view of a scanout surface with another pixel format of the same texel size (an sRGB view of a BGRA8 surface is what colour managed drawing samples and renders through) is a view of the
// card's copy, not of the texture's own image, whose pixels are old. One view per (card copy, format), dropped with the copy.
typedef struct { rn_vk_image *base, *view; MTLPixelFormat pf; } RNVramView;
static RNVramView g_vviews[64]; static unsigned g_vviewn;
static void rn_vram_views_drop(rn_vk *vk, rn_vk_image *base) {
    for (unsigned i = 0; i < g_vviewn;) if (g_vviews[i].base == base) { rn_vk_image_destroy(vk, g_vviews[i].view); g_vviews[i] = g_vviews[--g_vviewn]; } else i++;
}
static rn_vk_image *rn_vram_as(rn_vk *vk, rn_vk_image *base, MTLPixelFormat pf) {
    for (unsigned i = 0; i < g_vviewn; i++) if (g_vviews[i].base == base && g_vviews[i].pf == pf) return g_vviews[i].view;
    const int f = rn_vk_format_of(pf);
    if (!f || g_vviewn >= 64) return NULL;
    rn_vk_image *v = rn_vk_image_view(vk, base, f, NULL);
    if (!v) return NULL;
    g_vviews[g_vviewn++] = (RNVramView){base, v, pf};
    return v;
}
// The card copy of the frame each display head shows now (indexed by head 0 or 1).
static rn_vk_image *g_last_shown[2]; static size_t g_last_w[2], g_last_h[2];
static rn_vk_image *rn_last_shown_get(unsigned head, size_t w, size_t h) {
    if (head < 2 && g_last_shown[head] && g_last_w[head] == w && g_last_h[head] == h) return g_last_shown[head];
    return NULL;
}
static void rn_last_shown_set(unsigned head, rn_vk_image *img, size_t w, size_t h) {
    if (head >= 2) head = 0;
    g_last_shown[head] = img; g_last_w[head] = w; g_last_h[head] = h;
}
static void rn_last_shown_drop(rn_vk_image *img) {
    for (int i = 0; i < 2; i++) if (g_last_shown[i] == img) { g_last_shown[i] = NULL; g_last_w[i] = 0; g_last_h[i] = 0; }
}
static void rn_defer_drop(rn_vk_image *img);
static int rn_vram_fmt_family(int f) {
    if (f == RN_VK_BGRA8_SRGB) return RN_VK_BGRA8;
    if (f == RN_VK_RGBA8_SRGB) return RN_VK_RGBA8;
    return f;
}
static rn_vk_image *rn_display_vram_get(rn_vk *vk, RedNaviMTLTexture *rt, BOOL create) {
    static NSMutableDictionary<NSNumber *, NSValue *> *cache; static NSMutableArray<NSNumber *> *order;
    if (!rt->surf) return NULL;
    const uint32_t sid = (uint32_t)IOSurfaceGetID(rt->surf);
    RNScanSet *ss = rn_scan_set(vk, sid, rt->w, rt->h);
    if (!ss) return NULL;
    const unsigned head = ss->head < 2 ? ss->head : 0;
    const int wantFmt = rn_vk_format_of(rt->pf);
    if (!wantFmt) return NULL;
    @synchronized ([RedNaviMTLTexture class]) {
        if (!cache) { cache = [NSMutableDictionary new]; order = [NSMutableArray new]; }
        NSNumber *key = @(((unsigned long long)sid << 32) | ((unsigned long long)(head & 3u) << 30) | ((rt->w & 0x7FFF) << 15) | (rt->h & 0x7FFF));
        NSValue *v = cache[key];
        if (v) {        // least recently used goes first: the ring surfaces in use stay at the end, and the copy dropped for a new surface is one nothing has touched for longest
            rn_vk_image *old = (rn_vk_image *)v.pointerValue;
            if (rn_vram_fmt_family(rn_vk_image_rnfmt(old)) == rn_vram_fmt_family(wantFmt)) {
                if (order.lastObject != key && ![order.lastObject isEqual:key]) { [order removeObject:key]; [order addObject:key]; }
                return old;
            }
            rn_defer_drop(old); rn_last_shown_drop(old); rn_vram_views_drop(vk, old); rn_vk_image_destroy(vk, old);
            [cache removeObjectForKey:key]; [order removeObject:key];
        }
        if (!create) return NULL;
        rn_vk_image *img = rn_vk_image_create(vk, wantFmt, (uint32_t)rt->w, (uint32_t)rt->h);
        if (!img) return NULL;
        if (order.count >= 16) { rn_vk_image *ev = (rn_vk_image *)cache[order[0]].pointerValue; rn_defer_drop(ev); rn_last_shown_drop(ev); rn_vram_views_drop(vk, ev); rn_vk_image_destroy(vk, ev); [cache removeObjectForKey:order[0]]; [order removeObjectAtIndex:0]; }
        cache[key] = [NSValue valueWithPointer:img]; [order addObject:key];
        // A new ring surface starts with whatever the card's memory held, and CoreDisplay draws only what changed into it: the picture on the screen is its best starting point.
        rn_vk_image *last = rn_last_shown_get(head, rt->w, rt->h);
        rn_vk_image *shown = last ? last : (ss ? ss->img[0] : NULL);
        int copied = shown ? rn_vk_image_copy(vk, shown, img) : 0;
        if (copied && shown == last) { shown = ss ? ss->img[0] : NULL; copied = shown ? rn_vk_image_copy(vk, shown, img) : 0; }      // the last frame was of another mode
        if (copied) rn_log("direct scanout: the card copy for IOSurface %u could not be filled from the scanout", (unsigned)sid);
        {   // Experiment switch /Users/Shared/rednavi-magenta: a new ring surface starts as bright magenta instead of the picture on the screen, so that tiles CoreDisplay never draws show up.
            static int mag = -1;
            if (mag < 0) mag = access("/Users/Shared/rednavi-magenta", F_OK) == 0;
            if (mag) { rn_vk_target t = {.image = img, .clear = 1, .color = {1.f, 0.f, 1.f, 1.f}}; rn_vk_render_pass(vk, &t, 1, NULL, 0); }
        }
        rn_log("direct scanout: card copy for IOSurface %u (%lux%lu)", (unsigned)IOSurfaceGetID(rt->surf), (unsigned long)rt->w, (unsigned long)rt->h);
        return img;
    }
}
static rn_vk_image *rn_display_vram(rn_vk *vk, RedNaviMTLTexture *rt) { return rn_display_vram_get(vk, rt, YES); }
// A scanout surface that is sampled (CoreDisplay reads one ring surface while it draws into another) is read from the card's copy, which is where its pixels are now.
static rn_vk_image *rn_display_vram_peek(void *tp) {
    RedNaviMTLTexture *t = (__bridge RedNaviMTLTexture *)tp, *rt = t->parent ? t->parent : t;
    if (!rt->displayScan) return NULL;
    rn_vk *vk = rn_vk_shared();
    // With direct scanout a scanout surface's pixels are only ever on the card: its own image is never drawn into. A surface whose copy is not there (never drawn yet, or dropped
    // from the cache) is given one, filled from the picture on the screen; the texture's own image would be read as old pixels in exactly the rectangles a frame carries over.
    const uint32_t sid = rt->surf ? (uint32_t)IOSurfaceGetID(rt->surf) : 0u;
    if (!rn_scanout_image(vk, sid, rt->w, rt->h)) return NULL;
    rn_vk_image *vr = rn_display_vram_get(vk, rt, YES);
    if (!vr) return NULL;
    const int tf = rn_vk_format_of(t->pf);
    if (!tf || rn_vk_image_rnfmt(vr) == tf) return vr;
    if (t->texel != rt->texel || t->swz.red != MTLTextureSwizzleRed || t->swz.green != MTLTextureSwizzleGreen || t->swz.blue != MTLTextureSwizzleBlue || t->swz.alpha != MTLTextureSwizzleAlpha) return NULL;
    @synchronized ([RedNaviMTLTexture class]) { return rn_vram_as(vk, vr, t->pf); }
}
// A host write into a scanout surface (replaceRegion, a blit from a buffer, a blit between different pixel formats) lands in the texture's own image, which direct scanout never shows:
// the card copy keeps its old pixels there. Not handled; the log says whether a client ever does it, and how.
static void rn_display_host_write_note(void *tp, const char *how) {
    RedNaviMTLTexture *t = (__bridge RedNaviMTLTexture *)tp, *rt = t->parent ? t->parent : t;
    const uint32_t sid = rt->surf ? (uint32_t)IOSurfaceGetID(rt->surf) : 0u;
    if (!rt->displayScan || !rn_scanout_image(rn_vk_shared(), sid, rt->w, rt->h)) return;
    static atomic_uint said; const unsigned n = atomic_fetch_add(&said, 1);
    if (n < 20 || n % 1000 == 0) rn_log("direct scanout: %s writes the host image of scanout IOSurface %u, the card copy does not get it (%u such writes so far)", how, (unsigned)sid, n + 1);
}
static void rn_frame_done(void);
// Staged frames (rn_uapi.h RN_PRESENT_LEASE): the finished frame goes into a display surface the display is not scanning (leased from the kext for that IOSurface) and the kext flips
// to it when WindowServer shows the IOSurface, so a frame that CoreDisplay builds from several command buffers is never on the screen half done, and a surface being written is
// never scanned. Used when Head 0 has three surfaces; /Users/Shared/rednavi-nostage copies into surface 0 as before.
static int rn_stage_commit(uint32_t head, uint32_t id, uint32_t slot) {
    int (*present)(uint32_t, int) = rn_present_fn(rn_vk_shared());
    if (!present) return -1;
    const uint32_t cmd = (head == 1u ? 0xFFFF0110u : 0xFFFF0100u) | (slot & 0xFu);
    pthread_mutex_lock(&g_stage_mu); rn_stage_id_locked(present, id); int r = present(cmd, 0); pthread_mutex_unlock(&g_stage_mu); return r;
}
static rn_vk_image *rn_stage_lease(rn_vk *vk, uint32_t id, size_t w, size_t h, uint32_t *slot, uint32_t *headOut) {
    static int nostage = -1;
    if (nostage < 0) {
        nostage = access("/Users/Shared/rednavi-nostage", F_OK) == 0;
        if (nostage) rn_log("direct scanout: staged frames turned off by /Users/Shared/rednavi-nostage");
    }
    if (nostage || !id) return NULL;
    int (*present)(uint32_t, int) = rn_present_fn(vk);
    RNScanSet *set = present ? rn_scan_set(vk, id, w, h) : NULL;
    if (!set || (set->head != 0 && set->head != 1) || set->n != 3) return NULL;
    const uint32_t cmd = set->head == 1 ? 0xFFFF0210u : 0xFFFF0200u;
    pthread_mutex_lock(&g_stage_mu); rn_stage_id_locked(present, id);
    int sf = present(cmd, 0);        // the status of the answer is the display surface slot leased (0..2; negative: an error)
    pthread_mutex_unlock(&g_stage_mu);
    if (sf < 0 || sf > 2) return NULL;
    *slot = (uint32_t)sf;
    if (headOut) *headOut = set->head;
    return set->img[sf];
}
static void rn_scan_dump(rn_vk_image *src, size_t w, size_t h);
// A frame of the compositor can be spread over more than one command buffer into the same ring surface (measured: 40% of the copies came from the surface of the copy before, all
// within 4 ms), and a copy after the first of them shows an unfinished picture. The copy into the scanout therefore waits: it is made when a command buffer draws into another
// surface, or when nothing more was drawn into this one for RN_DEFER_MS (12 ms). /Users/Shared/rednavi-nodefer keeps the copy at the end of every command buffer.
static int rn_defer_on(void) { static int v = -1; if (v < 0) v = access("/Users/Shared/rednavi-nodefer", F_OK) != 0; return v; }
static os_unfair_lock g_defer_lock = OS_UNFAIR_LOCK_INIT;
typedef struct { rn_vk_image *src; uint32_t surfId; size_t w, h; uint64_t gen, lastSwitch; } RNDeferSlot;
static RNDeferSlot g_defer[2];
static void rn_defer_drop(rn_vk_image *img) {
    if (!img) return;
    os_unfair_lock_lock(&g_defer_lock);
    for (unsigned i = 0; i < 2; i++) if (g_defer[i].src == img) { g_defer[i].src = NULL; ++g_defer[i].gen; }
    os_unfair_lock_unlock(&g_defer_lock);
}
static void rn_defer_copy(rn_vk_image *src, uint32_t surfId, size_t w, size_t h) {
    rn_vk *vk = rn_vk_shared();
    rn_vk_image *scan = rn_scanout_image(vk, surfId, w, h);
    if (scan && rn_vk_image_copy(vk, src, scan) == 0) { rn_frame_note(src); rn_scan_dump(src, w, h); }
}
// How long a frame may rest before it is copied although nothing else was drawn: the Launchpad folder animation has command buffers 3 to 18 ms apart inside one frame, and a copy after 3 ms
// showed half frames (flicker between the two pictures and a black top, 2026-11-22; the same animation was clean with direct scanout off). Not verified that 12 ms is enough.
// While frames are changing surface (an animation) the wait is longer: a big folder has frames whose command buffers are further apart than 12 ms, and the next frame arriving on another
// surface is what finishes this one anyway. After 100 ms without a change of surface a single frame waits only RN_DEFER_MS.
#define RN_DEFER_MS 12
#define RN_DEFER_ANIM_MS 24
// /Users/Shared/rednavi-defer-ms (a number of milliseconds, read once at start) replaces the 12 ms idle wait and, if larger, the 60 ms animation wait: an experiment for the black top third that
// shows under GPU load (2026-11-29), where the command buffers of one frame may be further apart than 12 ms. Not a setting to keep: a longer wait adds latency to every frame.
static uint64_t rn_defer_idle_ms(void) { static uint64_t v; static dispatch_once_t once; dispatch_once(&once, ^{ v = RN_DEFER_MS; FILE *f = fopen("/Users/Shared/rednavi-defer-ms", "r"); unsigned n = 0; if (f) { if (fscanf(f, "%u", &n) == 1 && n >= 1 && n <= 500) { v = n; rn_log("direct scanout: idle wait %u ms (rednavi-defer-ms)", n); } fclose(f); } }); return v; }
static uint64_t rn_defer_anim_ms(void) { uint64_t i = rn_defer_idle_ms(); return i > RN_DEFER_ANIM_MS ? i : RN_DEFER_ANIM_MS; }
// The idle wait ends the frame only when no shader translation is running: with a cold translator cache WindowServer's encoding of one frame stops
// for each pipeline it compiles, so while a translation runs the wait starts again.
static void rn_defer_wait(dispatch_queue_t q, unsigned idx, uint64_t gen, uint64_t waitMs) {
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)waitMs * NSEC_PER_MSEC), q, ^{
        os_unfair_lock_lock(&g_defer_lock);
        RNDeferSlot *s = &g_defer[idx];
        BOOL current = s->gen == gen && s->src;
        if (current && rn_air_translations_running() > 0) { os_unfair_lock_unlock(&g_defer_lock); rn_defer_wait(q, idx, gen, waitMs); return; }
        os_unfair_lock_unlock(&g_defer_lock);
        if (!current) return;
        rn_vk *vk = rn_vk_shared();
        if (!vk) return;
        // Take the batch lock before popping s->src so this timer can never copy a VRAM surface after a concurrent clear/ColorFill pass overwrites it.
        rn_vk_batch_begin(vk);
        os_unfair_lock_lock(&g_defer_lock);
        current = s->gen == gen && s->src;
        if (current && rn_air_translations_running() > 0) { os_unfair_lock_unlock(&g_defer_lock); rn_vk_batch_end(vk); rn_defer_wait(q, idx, gen, waitMs); return; }
        rn_vk_image *mine = current ? s->src : NULL; const uint32_t msid = s->surfId; const size_t mw = s->w, mh = s->h;
        if (mine) s->src = NULL;
        os_unfair_lock_unlock(&g_defer_lock);
        BOOL copied = NO;
        if (mine) {
            rn_vk_image *scan = rn_scanout_image(vk, msid, mw, mh);
            if (scan && rn_vk_batch_copy(vk, mine, scan) == 0) copied = YES;
        }
        rn_vk_batch_end(vk);
        if (copied) { rn_frame_note(mine); rn_scan_dump(mine, mw, mh); }
    });
}
// Flush and cancel a deferred scanout copy before a new frame clears or overwrites the same offscreen VRAM surface (called inside an open batch).
static void rn_defer_before_overwrite(rn_vk *vk, rn_vk_image *vr) {
    if (!vk || !vr || !rn_defer_on()) return;
    rn_vk_image *mine = NULL; uint32_t msid = 0; size_t mw = 0, mh = 0;
    os_unfair_lock_lock(&g_defer_lock);
    for (unsigned i = 0; i < 2; i++) {
        if (g_defer[i].src == vr) {
            mine = g_defer[i].src; msid = g_defer[i].surfId; mw = g_defer[i].w; mh = g_defer[i].h;
            g_defer[i].src = NULL; ++g_defer[i].gen;
            break;
        }
    }
    os_unfair_lock_unlock(&g_defer_lock);
    if (mine) {
        rn_vk_image *scan = rn_scanout_image(vk, msid, mw, mh);
        if (scan && rn_vk_batch_copy(vk, mine, scan) == 0) rn_frame_note(mine);
    }
}
static dispatch_queue_t rn_defer_queue(void) {
    static dispatch_queue_t q; static dispatch_once_t once;
    dispatch_once(&once, ^{ q = dispatch_queue_create("rednavi.scanout", dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_USER_INTERACTIVE, 0)); });
    return q;
}
typedef struct { BOOL active, copiedOld; unsigned head; uint64_t gen, waitMs; rn_vk_image *old; size_t ow, oh; } RNDeferBatch;
static void rn_defer_batch_prepare(rn_vk *vk, rn_vk_image *src, uint32_t surfId, size_t w, size_t h, RNDeferBatch *out) {
    memset(out, 0, sizeof(*out));
    RNScanSet *set = rn_scan_set(vk, surfId, w, h);
    const unsigned idx = (set && set->head < 2) ? set->head : 0;
    os_unfair_lock_lock(&g_defer_lock);
    RNDeferSlot *slot = &g_defer[idx];
    rn_vk_image *old = slot->src != src ? slot->src : NULL; const uint32_t osid = slot->surfId; const size_t ow = slot->w, oh = slot->h;
    slot->src = src; slot->surfId = surfId; slot->w = w; slot->h = h;
    const uint64_t gen = ++slot->gen;
    static mach_timebase_info_data_t tb; if (!tb.denom) mach_timebase_info(&tb);
    const uint64_t nowAbs = mach_absolute_time();
    const uint64_t sinceMs = slot->lastSwitch ? (nowAbs - slot->lastSwitch) * tb.numer / tb.denom / 1000000ull : ~0ull;
    if (old) slot->lastSwitch = nowAbs;
    const uint64_t waitMs = sinceMs < 100 ? rn_defer_anim_ms() : rn_defer_idle_ms();
    os_unfair_lock_unlock(&g_defer_lock);
    out->active = YES; out->head = idx; out->gen = gen; out->waitMs = waitMs;
    if (old) {
        rn_vk_image *scan = rn_scanout_image(vk, osid, ow, oh);
        if (scan && rn_vk_batch_copy(vk, old, scan) == 0) { out->copiedOld = YES; out->old = old; out->ow = ow; out->oh = oh; }
    }
}
static void rn_defer_frame(rn_vk_image *src, uint32_t surfId, size_t w, size_t h) {
    RNScanSet *set = rn_scan_set(rn_vk_shared(), surfId, w, h);
    const unsigned idx = (set && set->head < 2) ? set->head : 0;
    os_unfair_lock_lock(&g_defer_lock);
    RNDeferSlot *slot = &g_defer[idx];
    rn_vk_image *old = slot->src != src ? slot->src : NULL; const uint32_t osid = slot->surfId; const size_t ow = slot->w, oh = slot->h;
    slot->src = src; slot->surfId = surfId; slot->w = w; slot->h = h;
    const uint64_t gen = ++slot->gen;
    static mach_timebase_info_data_t tb; if (!tb.denom) mach_timebase_info(&tb);
    const uint64_t nowAbs = mach_absolute_time();
    const uint64_t sinceMs = slot->lastSwitch ? (nowAbs - slot->lastSwitch) * tb.numer / tb.denom / 1000000ull : ~0ull;
    if (old) slot->lastSwitch = nowAbs;
    const uint64_t waitMs = sinceMs < 100 ? rn_defer_anim_ms() : rn_defer_idle_ms();
    os_unfair_lock_unlock(&g_defer_lock);
    if (old) rn_defer_copy(old, osid, ow, oh);         // the surface before this one is finished
    rn_defer_wait(rn_defer_queue(), idx, gen, waitMs);
}
static void rn_frame_done(void) {      // RN_PRESENT_FRAME_DONE through the bridge's present call (selector RN_UC_PRESENT)
    static int (*present)(uint32_t, int); static dispatch_once_t once;
    dispatch_once(&once, ^{ present = rn_vk_symbol(rn_vk_shared(), "rn_bridge_present"); });
    if (present) present(0xFFFF0001u, 0);
}

// Names of the functions that came from source libraries (rn_source_function). While there are any, each command buffer that uses one of them logs which before it
// goes to the card and logs again when the card is done: after a hang of the GPU queue, the last command buffer without its "done" line names the shaders it ran.
static NSMutableSet<NSString *> *g_srcnames;
static NSString *rn_srclib_used(NSArray *records) {
    NSMutableOrderedSet<NSString *> *used = nil;
    @synchronized ([RNRenderPass class]) {
        if (!g_srcnames.count) return nil;
        for (id rec in records) {
            if ([rec isKindOfClass:[RNRenderPass class]]) {
                for (RNDraw *d in ((RNRenderPass *)rec)->draws) for (int k = 0; k < 2; k++) {
                    NSString *n = d->pso ? d->pso->names[k] : nil;
                    if (n && [g_srcnames containsObject:n]) { if (!used) used = [NSMutableOrderedSet new]; [used addObject:n]; }
                }
            } else if ([rec isKindOfClass:[RNDispatch class]]) {
                NSString *n = ((RNDispatch *)rec)->pso ? ((RNDispatch *)rec)->pso->fname : nil;
                if (n && [g_srcnames containsObject:n]) { if (!used) used = [NSMutableOrderedSet new]; [used addObject:n]; }
            }
        }
    }
    return used ? [used.array componentsJoinedByString:@" "] : nil;
}

// Debugging (RN_CB_TRACE): every record of a command buffer in order, kernels by name with their grid, blits by kind and size, render passes by draw count.
static NSString *rn_records_desc(NSArray *records) {
    NSMutableString *m = [NSMutableString string];
    for (id rec in records) {
        if ([rec isKindOfClass:[RNRenderPass class]]) [m appendFormat:@" pass(%lu draws)", (unsigned long)((RNRenderPass *)rec)->draws.count];
        else if ([rec isKindOfClass:[RNDispatch class]]) { RNDispatch *d = rec; [m appendFormat:@" %@", d->pso && d->pso->fname ? d->pso->fname : @"?"]; }
        else if ([rec isKindOfClass:[RNBlit class]]) {
            RNBlit *b = rec;
            static const char *kn[] = {"buf>tex", "tex>buf", "tex>tex", "buf>buf", "fill", "mips", "sync"};
            [m appendFormat:@" blit:%s", b->kind >= 0 && b->kind < 7 ? kn[b->kind] : "?"];
            if (b->kind == 3 || b->kind == 4) [m appendFormat:@"(%lu)", (unsigned long)b->size];
            else if (b->st || b->dt) { RedNaviMTLTexture *t = b->dt ? b->dt : b->st; [m appendFormat:@"(%lux%lu fmt %lu)", (unsigned long)b->sz.width, (unsigned long)b->sz.height, (unsigned long)t.pixelFormat]; }
        } else [m appendFormat:@" %s", class_getName([rec class])];
    }
    return m;
}

// After a batch failed (the card did not finish it in time: a hung shader, most likely), what was in it: one line per record, with the SPIR-V hash of each pipeline stage
// (RN_DUMP_SPV logs the same hashes when the modules are made and writes the modules out), the targets and the draw counts. The card cannot be asked which draw hung.
// Debugging: RN_SKIP_SPV=hash,hash,... (the FNV-1a hashes of SPIR-V modules, as the failed-batch report and RN_DUMP_SPV print them, 8 hex digits). A draw whose vertex or fragment module
// is listed is recorded with no instances: the way to find which of a hung batch's shaders hangs the card without running it.
static BOOL rn_skip_spv(RedNaviMTLRenderPipelineState *p) {
    static uint32_t list[32]; static unsigned n; static dispatch_once_t once;
    dispatch_once(&once, ^{
        const char *e = getenv("RN_SKIP_SPV");
        for (char *q = (char *)e; q && *q && n < 32; ) { char *end; unsigned long v = strtoul(q, &end, 16); if (end == q) break; list[n++] = (uint32_t)v; q = *end ? end + 1 : end; }
        if (n) rn_log("RN_SKIP_SPV: %u modules skipped", n);
    });
    if (!n || !p) return NO;
    for (unsigned i = 0; i < n; i++) if (list[i] == p->spvHash[0] || list[i] == p->spvHash[1]) {
        static atomic_int said; if (atomic_fetch_add(&said, 1) < 20) rn_log("RN_SKIP_SPV: draw with %08x/%08x skipped", p->spvHash[0], p->spvHash[1]);
        return YES;
    }
    return NO;
}
static void rn_log_failed_records(NSArray *records) {
    unsigned i = 0;
    for (id rec in records) {
        if ([rec isKindOfClass:[RNRenderPass class]]) {
            RNRenderPass *rp = rec;
            NSMutableString *t = [NSMutableString string];
            for (unsigned k = 0; k < rp->nt; k++) { RedNaviMTLTexture *x = rp->tex[k]; if (x) [t appendFormat:@" %lux%lu pf %lu x%lu%s%s", (unsigned long)x->w, (unsigned long)x->h, (unsigned long)x->pf, (unsigned long)x->samples_, rp->resolve[k] ? " resolve" : "", x->surf ? " iosurface" : ""]; }
            if (rp->depthTex) [t appendFormat:@" depth %lux%lu pf %lu", (unsigned long)rp->depthTex->w, (unsigned long)rp->depthTex->h, (unsigned long)rp->depthTex->pf];
            rn_log("failed batch: record %u: render pass, %lu draws, targets%s", i, (unsigned long)rp->draws.count, t.UTF8String);
            unsigned j = 0;
            for (RNDraw *d in rp->draws) {
                if (j < 40) rn_log("failed batch:   draw %u: pipeline %p (%s/%s) spv %08x/%08x, prim %u, %u %s from %u, %u instances", j, (__bridge void *)d->pso,
                                   d->pso && d->pso->names[0] ? d->pso->names[0].UTF8String : "?", d->pso && d->pso->names[1] ? d->pso->names[1].UTF8String : "?", d->pso ? d->pso->spvHash[0] : 0, d->pso ? d->pso->spvHash[1] : 0,
                                   d->prim, d->vertexCount, d->indexBuf ? "indices" : "vertices", d->vertexStart, d->instanceCount);
                j++;
            }
        } else if ([rec isKindOfClass:[RNDispatch class]]) {
            RNDispatch *d = rec;
            rn_log("failed batch: record %u: dispatch %s (pipeline %p), grid %lux%lux%lu, threadgroup %lux%lux%lu", i, d->pso && d->pso->fname ? d->pso->fname.UTF8String : "?", (__bridge void *)d->pso,
                   (unsigned long)d->threads.width, (unsigned long)d->threads.height, (unsigned long)d->threads.depth, (unsigned long)d->tpt.width, (unsigned long)d->tpt.height, (unsigned long)d->tpt.depth);
        } else if ([rec isKindOfClass:[RNBlit class]]) {
            RNBlit *b = rec;
            rn_log("failed batch: record %u: blit kind %d, size %lu, region %lux%lu", i, b->kind, (unsigned long)b->size, (unsigned long)b->sz.width, (unsigned long)b->sz.height);
        } else rn_log("failed batch: record %u: %s", i, object_getClassName(rec));
        i++;
    }
}

// The card-side copies between a surface and its VRAM image (inside the open batch), and the seed moves of the surfaces so written (an empty write lock, as the CPU copy does).
static inline BOOL rn_cardcopy(RedNaviMTLTexture *t) { return t->shadow || t->hbuf; }
static void rn_shadow_load(rn_vk *vk, NSOrderedSet<RedNaviMTLTexture *> *used) {
    // The copy in is skipped when the surface has not changed since the card's image last matched it: every writer bumps the seed (our own copy back does, see rn_seed_bump; the CPU does when it
    // unlocks a write lock; the video decoder does after each frame). A browser's render target is rewritten by the card alone, so after its first use it is never copied in again.
    // Switch /Users/Shared/rednavi-noseedskip copies in every time, as before.
    static int off = -1; if (off < 0) off = access("/Users/Shared/rednavi-noseedskip", F_OK) == 0;
    for (RedNaviMTLTexture *t in used) {
        if (!rn_cardcopy(t)) continue;
        const uint32_t seed = IOSurfaceGetSeed(t->surf);
        if (!off && t->cardValid && t->cardSeed == seed) { atomic_fetch_add(&g_sc_skip, 1); continue; }   // the video decoder bumps the seed after each frame
        atomic_fetch_add(&g_sc_copy, 1); atomic_fetch_add(&g_sc_bytes, (unsigned long)t->w * t->h * t->texel); if (!t->cardSeed) atomic_fetch_add(&g_sc_first, 1);
        if (t->hbuf ? rn_vk_batch_host_copy(vk, t->img, t->hbuf, t->hoff, t->hpitch, 0, 0, (uint32_t)t->w, (uint32_t)t->h, 1) : rn_vk_batch_copy_open(vk, t->shadow, t->img)) { t->cardValid = NO; static unsigned said; if (said++ < 20) rn_log("iosurface %u: the copy into the card's image failed", (unsigned)IOSurfaceGetID(t->surf)); }
        else { t->cardSeed = seed; t->cardValid = YES; }
    }
}
static void rn_shadow_store(rn_vk *vk, NSOrderedSet<RedNaviMTLTexture *> *dirty) {
    static int nostore = -1; if (nostore < 0) nostore = access("/Users/Shared/rednavi-nostore", F_OK) == 0;   // experiment: nothing is copied back to the surfaces
    if (nostore) return;
    for (RedNaviMTLTexture *t in dirty) if (t->hbuf ? rn_vk_batch_host_copy(vk, t->img, t->hbuf, t->hoff, t->hpitch, 0, 0, (uint32_t)t->w, (uint32_t)t->h, 0) : rn_vk_batch_copy_open(vk, t->img, t->shadow)) { static unsigned said; if (said++ < 20) rn_log("iosurface %u: the copy back from the card's image failed", (unsigned)IOSurfaceGetID(t->surf)); }
}
// Metal textures made over one IOSurface share its memory; here each has an image of its own on the card. What one of them wrote reaches the surface only at the end of the batch, so before a
// record uses a texture, a write still pending in another texture of the same surface and plane goes to the surface, and every texture that lags behind is loaded again before its next use
// (Core Image renders a picture in parts this way: Preview showed blank pictures. Found by Mohamed Khairy, 2026-12-25). A surface with one texture costs nothing but the comparison.
static BOOL rn_same_surface(RedNaviMTLTexture *a, RedNaviMTLTexture *b) { return a->surf && b->surf && a->surfPlane == b->surfPlane && (a->surf == b->surf || IOSurfaceGetID(a->surf) == IOSurfaceGetID(b->surf)); }
static BOOL rn_shadow_has_siblings(NSOrderedSet<RedNaviMTLTexture *> *used) {
    const NSUInteger n = used.count;
    for (NSUInteger i = 1; i < n; i++) if (rn_cardcopy(used[i])) for (NSUInteger j = 0; j < i; j++) if (rn_cardcopy(used[j]) && rn_same_surface(used[i], used[j])) return YES;
    return NO;
}
static void rn_shadow_siblings(rn_vk *vk, RedNaviMTLTexture *t, NSOrderedSet<RedNaviMTLTexture *> *used, NSMutableOrderedSet<RedNaviMTLTexture *> *dirty, NSMutableOrderedSet<RedNaviMTLTexture *> *early) {
    RedNaviMTLTexture *d = nil;
    for (RedNaviMTLTexture *x in dirty) if (x != t && rn_same_surface(x, t)) { d = x; break; }
    if (d) {
        rn_shadow_store(vk, [NSOrderedSet orderedSetWithObject:d]);
        [dirty removeObject:d];
        [early addObject:d];
        for (RedNaviMTLTexture *x in used) if (x != d && rn_cardcopy(x) && rn_same_surface(x, d)) x->cardValid = NO;
        static unsigned said; if (said++ < 8) rn_log("iosurface %u: a write is passed on to another texture of the surface", (unsigned)IOSurfaceGetID(d->surf));
    }
    if (!t->cardValid) rn_shadow_load(vk, [NSOrderedSet orderedSetWithObject:t]);
}
// The surfaces stored early changed too: their seed moves. The image may be older than the surface by now, so it is loaded again in the next command buffer. Before rn_seed_bump, which gives the
// last writer the final seed.
static void rn_seed_bump_early(NSMutableOrderedSet<RedNaviMTLTexture *> *early, NSOrderedSet<RedNaviMTLTexture *> *dirty) {
    for (RedNaviMTLTexture *t in early) {
        if ([dirty containsObject:t]) continue;
        if (IOSurfaceLock(t->surf, 0, NULL) == kIOReturnSuccess) IOSurfaceUnlock(t->surf, 0, NULL);
        t->cardValid = NO;
    }
    [early removeAllObjects];
}
// A zero-copy surface the card drew into moves its seed too, as Apple's drivers do after a GPU write: a reader in another process that skips unchanged surfaces by their seed (rn_shadow_load)
// otherwise keeps the first picture. ScreenCaptureKit's frames are such surfaces, drawn by WindowServer: Discord's screen-share preview and stream stayed on the first frame (2026-12-21).
// An empty write lock costs about 1.3 us on the desktop.
static void rn_seed_bump(NSOrderedSet<RedNaviMTLTexture *> *written, NSOrderedSet<RedNaviMTLTexture *> *stored) {
    for (RedNaviMTLTexture *t in written) {
        if (rn_cardcopy(t) && [stored containsObject:t])
            { if (IOSurfaceLock(t->surf, 0, NULL) == kIOReturnSuccess) IOSurfaceUnlock(t->surf, 0, NULL); t->cardSeed = IOSurfaceGetSeed(t->surf); t->cardValid = YES; }   // the surface now holds what the card has
        else if (t->zeroCopy && t->surf && IOSurfaceLock(t->surf, 0, NULL) == kIOReturnSuccess) IOSurfaceUnlock(t->surf, 0, NULL);
    }
}

// The clock of CACurrentMediaTime, which GPUStartTime and GPUEndTime are read against.
static double rn_media_time(void) { static mach_timebase_info_data_t tb; if (!tb.denom) mach_timebase_info(&tb); return (double)mach_absolute_time() * tb.numer / tb.denom / 1e9; }
@implementation RedNaviMTLCommandBuffer
+ (void)load { class_addProtocol(self, @protocol(MTLCommandBuffer)); }
- (NSMutableDictionary *)userDictionary { @synchronized (self) { if (!userDict_) userDict_ = [NSMutableDictionary new]; return userDict_; } }
- (instancetype)initWithQueue:(id<MTLCommandQueue>)q device:(id<MTLDevice>)d {
    if ((self = [super init])) {
        queue = q; dev = d; records = [NSMutableArray new]; completed = [NSMutableArray new]; scheduled = [NSMutableArray new]; presents = [NSMutableArray new];
        st = MTLCommandBufferStatusNotEnqueued;
        done = dispatch_semaphore_create(0);
        schedDone = dispatch_semaphore_create(0);
    }
    return self;
}
- (id<MTLDevice>)device { return dev; }
- (id<MTLCommandQueue>)commandQueue { return queue; }
- (BOOL)retainedReferences { return YES; }
- (NSString *)label { return label_; }
- (void)setLabel:(NSString *)l { label_ = [l copy]; }
- (MTLCommandBufferStatus)status { return st; }
- (NSError *)error { return err; }
- (CFTimeInterval)GPUStartTime { return gpuStart; }
- (CFTimeInterval)GPUEndTime { return gpuEnd; }
- (CFTimeInterval)kernelStartTime { return hostStart; }
- (CFTimeInterval)kernelEndTime { return gpuEnd; }
- (void)enqueue { if (st == MTLCommandBufferStatusNotEnqueued) st = MTLCommandBufferStatusEnqueued; }
// A handler added after the commit has nothing left to wait for (the commit is synchronous): it runs now. The arrays are guarded because other threads add handlers while a commit walks them.
- (void)addScheduledHandler:(MTLCommandBufferHandler)block {
    BOOL now; @synchronized(scheduled) { now = schedPublished; if (!now) [scheduled addObject:[block copy]]; }
    if (now) block((id)self);
}
- (void)addCompletedHandler:(MTLCommandBufferHandler)block {
    BOOL now; @synchronized(completed) { now = st == MTLCommandBufferStatusCompleted || (st == MTLCommandBufferStatusError && handlersRun); if (!now) [completed addObject:[block copy]]; }
    if (now) block((id)self);
}
// "Scheduled" tells a client that others may now use what the buffer writes: Chromium hands the IOSurface to CoreAnimation at that point. Apple's drivers make WindowServer's read wait for
// the GPU; nothing does that here, so a buffer that writes an IOSurface is published only after the card has finished and the surface holds the result (publishing at the start of the body
// is the suspected cause of Brave's widgets and YouTube's controls flickering). Any other buffer is published when its body starts, which also means that everything committed before it on
// the queue is done. WindowServer keeps the earlier behaviour (published at the start, waitUntilScheduled returns at once).
- (void)publishScheduled {
    NSArray *handlers;
    @synchronized(scheduled) { if (schedPublished) return; schedPublished = YES; handlers = [scheduled copy]; [scheduled removeAllObjects]; }
    dispatch_semaphore_signal(schedDone);       // before the handlers: one of them may call waitUntilScheduled
    for (MTLCommandBufferHandler h in handlers) h((id)self);
}
- (void)waitUntilScheduled {
    if (rn_is_ws() || st < MTLCommandBufferStatusCommitted || dispatch_get_specific(g_commit_key) == g_commit_key) return;     // on the commit queue itself waiting would never end
    dispatch_semaphore_wait(schedDone, DISPATCH_TIME_FOREVER);
    dispatch_semaphore_signal(schedDone);
}
// Private MTLCommandBuffer selectors that MetalPerformanceShaders sends (Geekbench, 2026-11-22). The root of a buffer that wraps no other is the buffer itself; with nil, MPSAutoCache
// crashed on a recursive os_unfair_lock in the next call.
- (id)rootCommandBuffer { return self; }
- (uint64_t)globalTraceObjectID { return (uint64_t)(uintptr_t)self; }
// Private variants of commit that SkyLight and CoreAnimation use (SkyLight's MetalContext::Flush sends commitAndWaitUntilSubmitted, found with tools/ws_flush.sh): the commit here is synchronous,
// so the buffer is submitted and completed when it returns. Without them the message is unimplemented and WindowServer's composition never reaches the GPU.
// In WindowServer "submitted" and "scheduled" do not wait for the card: the body runs on the serial commit queue in order, and a host access
// to a texture waits for the buffers that use it (rn_tex_wait_idle). WindowServer's main thread then goes on with the next frame while the previous one is recorded and drawn.
// On by default since 2026-12-23. It used to need the file /Users/Shared/rednavi-asyncflush, so an installation without that file waited for the card in every frame.
// /Users/Shared/rednavi-noasyncflush turns it off; looked at again every 64 flushes, so that it can be switched while WindowServer runs (a restart logs the user out).
static BOOL rn_async_flush(void) { static int v = 0; static unsigned n; if ((n++ & 63) == 0) v = rn_is_ws() && access("/Users/Shared/rednavi-noasyncflush", F_OK) != 0; return v; }
// Not unbounded: the first try let WindowServer run ahead of the card until the animation played in slow motion (the display showed frames that were many frames old). Before each flush
// the one from two flushes back has to be complete, so at most two are in flight (the one being drawn and the one being recorded).
- (void)rn_asyncFlush {
    // Pace scanout CBs independently per display head (2 deep per head) so Pipe 0 (144 Hz) never waits on Pipe 1 (60 Hz),
    // and use a 16-slot safety ring for non-scanout intermediate CBs (e.g. macOS 26 Liquid Glass variable-blur mips) so a
    // 5-9 CB CGXUpdateDisplay frame never wraps and stalls mid-frame behind its own blur passes.
    static NSLock *lk;
    static __strong RedNaviMTLCommandBuffer *scanRing[2][2];
    static unsigned scanN[2];
    static __strong RedNaviMTLCommandBuffer *cbRing[16];
    static unsigned cbN;
    static dispatch_once_t once;
    dispatch_once(&once, ^{ lk = [NSLock new]; });
    // A buffer that draws into an IOSurface another process reads (the capture of a window for the Dock's minimized preview, a Mission Control thumbnail) must have run when the call returns:
    // WindowServer answers the client right after the flush. Only the display's own surfaces may be left to run behind the caller.
    __block BOOL foreign = NO;
    __block RedNaviMTLTexture *scanTex = nil;
    [self eachTexture:^(RedNaviMTLTexture *t, BOOL written) {
        if (!written || !t) return;
        RedNaviMTLTexture *rt = t->parent ? t->parent : t;
        if (rt->surf && !rt->displayScan) foreign = YES;
        else if (rt->displayScan && rt->surf) scanTex = rt;
    }];
    if (foreign) { [self commitAsync:YES]; return; }
    static int syncFin = -1; static unsigned finN;
    if ((finN++ & 63u) == 0 || syncFin < 0) syncFin = access("/Users/Shared/rednavi-syncfinish", F_OK) == 0;
    if (!syncFin && !presents.count && records.count > 0) {
        BOOL gpuOnly = YES;
        for (id rec in records) {
            if ([rec isKindOfClass:[RNRenderPass class]]) continue;
            if ([rec isKindOfClass:[RNBlit class]]) {
                const int bk = ((RNBlit *)rec)->kind;
                if (bk != 1 && bk != 6) continue;
            }
            gpuOnly = NO; break;
        }
        if (gpuOnly) self->asyncIntermediate_ = YES;
    }
    RedNaviMTLCommandBuffer *old = nil;
    rn_vk *fvk = scanTex ? rn_vk_shared() : NULL;
    const uint32_t fsid = (scanTex && scanTex->surf) ? (uint32_t)IOSurfaceGetID(scanTex->surf) : 0u;
    RNScanSet *set = (fvk && fsid) ? rn_scan_set(fvk, fsid, scanTex->w, scanTex->h) : NULL;
    const unsigned h = (set && set->head < 2u) ? set->head : 0u;
    if (scanTex && (!set || rn_surf_should_present(fvk, fsid, h))) {
        [lk lock]; old = scanRing[h][scanN[h] & 1u]; scanRing[h][scanN[h] & 1u] = self; scanN[h]++; [lk unlock];
    } else {
        [lk lock]; old = cbRing[cbN & 15u]; cbRing[cbN & 15u] = self; cbN++; [lk unlock];
    }
    [self commitAsync:NO];
    if (old && old != self) [old rn_waitCompleted];
}
- (void)commitAndWaitUntilSubmitted { if (rn_async_flush()) [self rn_asyncFlush]; else [self commitAsync:YES]; }
- (void)commitAndWaitUntilScheduled { if (rn_async_flush()) [self rn_asyncFlush]; else [self commitAsync:YES]; }
- (void)commitAndWaitUntilCompleted { [self commitAsync:YES]; }
// The first version runs everything at commit, so a drawable is presented at the end of commit.
- (void)encodeSignalEvent:(id<MTLEvent>)event value:(uint64_t)value {
    RNEventOp *o = [RNEventOp new]; o->event = (RedNaviMTLSharedEvent *)event; o->value = value; [records addObject:o];
}
- (void)encodeWaitForEvent:(id<MTLEvent>)event value:(uint64_t)value {
    RNEventOp *o = [RNEventOp new]; o->event = (RedNaviMTLSharedEvent *)event; o->value = value; o->wait = YES; [records addObject:o];
}
- (void)presentDrawable:(id<MTLDrawable>)drawable { if (drawable) [presents addObject:drawable]; }
- (void)presentDrawable:(id<MTLDrawable>)drawable atTime:(CFTimeInterval)presentationTime { [self presentDrawable:drawable]; }
- (void)presentDrawable:(id<MTLDrawable>)drawable afterMinimumDuration:(CFTimeInterval)duration { [self presentDrawable:drawable]; }
- (void)pushDebugGroup:(NSString *)string {}
- (void)popDebugGroup {}
- (id<MTLComputeCommandEncoder>)computeCommandEncoder { return (id)[[RedNaviMTLComputeCommandEncoder alloc] initWithCommandBuffer:self]; }
- (id<MTLComputeCommandEncoder>)computeCommandEncoderWithDispatchType:(MTLDispatchType)t { return [self computeCommandEncoder]; }
- (id<MTLBlitCommandEncoder>)blitCommandEncoder { return (id)[[RedNaviMTLBlitCommandEncoder alloc] initWithCommandBuffer:self]; }
- (id<MTLBlitCommandEncoder>)blitCommandEncoderWithDescriptor:(MTLBlitPassDescriptor *)d { return [self blitCommandEncoder]; }
- (id<MTLRenderCommandEncoder>)renderCommandEncoderWithDescriptor:(MTLRenderPassDescriptor *)d {
    if ((rn_diag && getenv("RN_LOG_BUFFERS"))) rn_log("render pass encoder on command buffer %p, thread %p", self, (void *)pthread_self());
    RNRenderPass *rp = [RNRenderPass new];
    rp->draws = [NSMutableArray new];
    for (NSUInteger i = 0; i < 8; i++) {
        MTLRenderPassColorAttachmentDescriptor *ca = d.colorAttachments[i];
        if (!ca.texture) break;
        if (![ca.texture isKindOfClass:[RedNaviMTLTexture class]]) { rn_log("renderCommandEncoder: attachment %lu is not a RedNavi texture", (unsigned long)i); return nil; }
        rp->tex[i] = (RedNaviMTLTexture *)ca.texture;
        // A pass into a lower mipmap level: QuartzCore's glass on macOS 26 draws each level of its blur pyramid into level n of one texture, sampling level n - 1 with an explicit LOD.
        // Drawn into level 0 instead, the level the next pass samples stayed black (a dark rectangle in the Dock and the Finder sidebar). The pass targets a view of that one level.
        if (ca.level || ca.slice || RN_LAYERED(rp->tex[i]->ttype)) {
            const NSUInteger nsl = RN_LAYERED(rp->tex[i]->ttype) ? (rp->tex[i]->d ? rp->tex[i]->d : 1) : 1;
            RedNaviMTLTexture *lt = (ca.level < rp->tex[i].mipmapLevelCount && ca.slice < nsl)
                ? [rp->tex[i] viewWithPixelFormat:rp->tex[i]->pf swizzle:NULL levels:NSMakeRange(ca.level, 1) slices:NSMakeRange(ca.slice, 1) asType:MTLTextureType2D]
                : nil;
            if (lt) rp->tex[i] = lt;
            else { static int said; if (said++ < 8) rn_log("renderCommandEncoder: attachment %lu level %lu slice %lu of texture (%lu levels, %lu slices): no view", (unsigned long)i, (unsigned long)ca.level, (unsigned long)ca.slice, (unsigned long)rp->tex[i].mipmapLevelCount, (unsigned long)nsl); }
        }
        if (ca.depthPlane) { static int said; if (said++ < 8) rn_log("renderCommandEncoder: attachment %lu depth plane %lu ignored (drawn into the first)", (unsigned long)i, (unsigned long)ca.depthPlane); }
        rp->clear[i] = ca.loadAction == MTLLoadActionClear;
        rp->store[i] = ca.storeAction != MTLStoreActionDontCare;
        if ((ca.storeAction == MTLStoreActionMultisampleResolve || ca.storeAction == MTLStoreActionStoreAndMultisampleResolve) && ca.resolveTexture) {
            if (![ca.resolveTexture isKindOfClass:[RedNaviMTLTexture class]] || ca.resolveLevel || ca.resolveSlice || ca.resolveDepthPlane) rn_log("renderCommandEncoder: resolve target of attachment %lu is not a level 0 slice 0 RedNavi texture, ignored", (unsigned long)i);
            else { rp->resolve[i] = (RedNaviMTLTexture *)ca.resolveTexture; rp->store[i] = YES; }
        }
        rp->clearColor[i][0] = (float)ca.clearColor.red; rp->clearColor[i][1] = (float)ca.clearColor.green; rp->clearColor[i][2] = (float)ca.clearColor.blue; rp->clearColor[i][3] = (float)ca.clearColor.alpha;
        rp->nt = (unsigned)i + 1;
    }
    id<MTLTexture> dtex = d.depthAttachment.texture ?: d.stencilAttachment.texture;
    if (dtex) {
        RedNaviMTLTexture *dt = (RedNaviMTLTexture *)dtex;
        if (![dtex isKindOfClass:[RedNaviMTLTexture class]] || !dt->dep) rn_log("renderCommandEncoder: the depth attachment is not a RedNavi depth texture, ignored");
        else {
            rp->depthTex = dt;
            rp->clearDepth = d.depthAttachment.texture && d.depthAttachment.loadAction == MTLLoadActionClear;
            rp->clearStencil = d.stencilAttachment.texture && d.stencilAttachment.loadAction == MTLLoadActionClear;
            rp->depthValue = (float)d.depthAttachment.clearDepth; rp->stencilValue = d.stencilAttachment.clearStencil;
        }
    }
    if (!rp->nt && rp->depthTex) {                    // depth only: the pipelines write no colour, into a scratch target of the depth's size (kept per size)
        static NSMutableDictionary<NSNumber *, RedNaviMTLTexture *> *scratch;
        static dispatch_once_t once; dispatch_once(&once, ^{ scratch = [NSMutableDictionary new]; });
        const NSUInteger dsamples = rp->depthTex->samples_ > 1 ? rp->depthTex->samples_ : 1;   // the scratch target has the depth's sample count
        NSNumber *key = @((uint64_t)rp->depthTex->w << 32 | (uint64_t)rp->depthTex->h << 8 | dsamples);
        RedNaviMTLTexture *sc;
        @synchronized (scratch) {
            sc = scratch[key];
            if (!sc) {
                MTLTextureDescriptor *sd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:rp->depthTex->w height:rp->depthTex->h mipmapped:NO];
                sd.usage = MTLTextureUsageRenderTarget;
                if (dsamples > 1) { sd.textureType = MTLTextureType2DMultisample; sd.sampleCount = dsamples; }
                sc = [[RedNaviMTLTexture alloc] initWithDevice:dev descriptor:sd];
                if (sc) scratch[key] = sc;
            }
        }
        if (!sc) { rn_log("renderCommandEncoder: no scratch target for a depth-only pass %lux%lu", (unsigned long)rp->depthTex->w, (unsigned long)rp->depthTex->h); return nil; }
        rp->tex[0] = sc; rp->nt = 1;
    }
    if (!rp->nt) { rn_log("renderCommandEncoder: no colour or depth attachment"); return nil; }
    // The render area: QuartzCore's blur chains draw each level into the top left corner of one texture with loadAction Clear and the pass limited to that corner (macOS 26 glass).
    if (d.renderTargetWidth && d.renderTargetHeight && (d.renderTargetWidth < rp->tex[0]->w || d.renderTargetHeight < rp->tex[0]->h)) {
        rp->areaW = (uint32_t)d.renderTargetWidth; rp->areaH = (uint32_t)d.renderTargetHeight;
        static int said; if (said++ < 12) rn_log("render pass with a render area of %lux%lu in a %lux%lu attachment (clear %d)", (unsigned long)d.renderTargetWidth, (unsigned long)d.renderTargetHeight, (unsigned long)rp->tex[0]->w, (unsigned long)rp->tex[0]->h, rp->clear[0]);
    }
    return (id)[[RedNaviMTLRenderCommandEncoder alloc] initWithCommandBuffer:self pass:rp];
}
- (void)runRenderPass:(RNRenderPass *)rp {
    rn_vk *vk = rn_vk_shared();
    NSUInteger nd = rp->draws.count;
    if (rn_diag && getenv("RN_MAX_DRAWS") && nd > (NSUInteger)atoi(getenv("RN_MAX_DRAWS"))) nd = (NSUInteger)atoi(getenv("RN_MAX_DRAWS"));   // debugging: only the first n draws of every pass
    rn_vk_target tg[8];
    BOOL direct = NO;
    rn_vk_image *directRoot = NULL;
    for (unsigned i = 0; i < rp->nt; i++) { tg[i] = (rn_vk_target){rp->tex[i]->img, rp->clear[i], {rp->clearColor[i][0], rp->clearColor[i][1], rp->clearColor[i][2], rp->clearColor[i][3]}, !rp->store[i]}; tg[i].area_w = rp->areaW; tg[i].area_h = rp->areaH;
        if (rp->resolve[i] && rp->resolve[i]->img && rp->tex[i]->img && rn_vk_image_samples(rp->tex[i]->img) > 1) tg[i].resolve = rp->resolve[i]->img;   // resolved on the card after the pass
        RedNaviMTLTexture *rt = rp->tex[i]->parent ? rp->tex[i]->parent : rp->tex[i];
        const uint32_t rtid = rt->surf ? (uint32_t)IOSurfaceGetID(rt->surf) : 0u;
        if (rt->displayScan && rp->tex[i]->texel == rt->texel && rn_scanout_image(vk, rtid, rt->w, rt->h)) {
            rn_vk_image *rootVr = rn_display_vram(vk, rt);
            rn_vk_image *vr = rootVr;
            if (vr && rn_vk_image_rnfmt(vr) != rn_vk_format_of(rp->tex[i]->pf)) { @synchronized ([RedNaviMTLTexture class]) { vr = rn_vram_as(vk, vr, rp->tex[i]->pf); } }
            if (vr) { tg[i].image = vr; direct = YES; if (i == 0) directRoot = rootVr; }
        } }
    {   // /Users/Shared/rednavi-probe-pass: every 50th pass into a surface of 1 M pixels or more (at most 80 lines): what the target is, to see where a frame goes that does not reach the scanout
        static unsigned seen, said; static int on = -1;
        if (on < 0) { struct stat pst; on = rn_diag && stat("/Users/Shared/rednavi-probe-pass", &pst) == 0; }
        RedNaviMTLTexture *t0 = on && rp->nt ? (rp->tex[0]->parent ? rp->tex[0]->parent : rp->tex[0]) : NULL;
        if (t0 && t0->w * t0->h >= 1000000 && (seen++ % 50) == 0 && said < 80) {
            said++;
            const uint32_t t0id = t0->surf ? (uint32_t)IOSurfaceGetID(t0->surf) : 0u;
            CFTypeRef nm = t0->surf ? IOSurfaceCopyValue(t0->surf, CFSTR("IOSurfaceName")) : NULL;
            rn_log("probe pass: %lux%lu pf %lu texel %lu, surface %u '%s', displayScan %d, scanout image %d, %u targets, %lu draws, first %s", (unsigned long)t0->w, (unsigned long)t0->h, (unsigned long)rp->tex[0]->pf, (unsigned long)t0->texel, (unsigned)t0id,
                   nm && CFGetTypeID(nm) == CFStringGetTypeID() ? [(__bridge NSString *)nm UTF8String] : "-", t0->displayScan, t0->displayScan ? (rn_scanout_image(vk, t0id, t0->w, t0->h) != NULL) : -1, rp->nt, (unsigned long)nd, nd ? ((RNDraw *)rp->draws[0])->pso->names[1].UTF8String : "-");
            if (nm) CFRelease(nm);
        }
    }
    if ((rn_diag && getenv("RN_LOG_DRAWS")))
        for (unsigned i = 0; i < rp->nt; i++) rn_log("pass: target %u %lux%lu/%lu %s %s clear (%.2f %.2f %.2f %.2f), %lu draws", i, (unsigned long)rp->tex[i]->w, (unsigned long)rp->tex[i]->h, (unsigned long)rp->tex[i]->pf, rp->tex[i]->parent ? "view" : "texture", rp->clear[i] ? "with" : "no", rp->clearColor[i][0], rp->clearColor[i][1], rp->clearColor[i][2], rp->clearColor[i][3], (unsigned long)nd);
    {   // /Users/Shared/rednavi-probe-display: what the render passes into display-sized surfaces are (which one CoreDisplay's final pass is), the first few of each kind
        static unsigned said; struct stat pst;
        if (said < 14 && rp->tex[0] && rp->tex[0]->surf && rp->tex[0]->w == 1920 && rp->tex[0]->h == 1080 && rn_diag && stat("/Users/Shared/rednavi-probe-display", &pst) == 0) {
            said++;
            CFDictionaryRef props = IOSurfaceCopyAllValues(rp->tex[0]->surf);
            NSString *pd = props ? [(__bridge NSDictionary *)props description] : @"-";
            rn_log("display-sized pass: IOSurface %u, %lu targets, %lu draws, first draw %s / %s, properties %s", (unsigned)IOSurfaceGetID(rp->tex[0]->surf), (unsigned long)rp->nt, (unsigned long)nd,
                   nd ? ((RNDraw *)rp->draws[0])->pso->names[0].UTF8String : "-", nd ? ((RNDraw *)rp->draws[0])->pso->names[1].UTF8String : "-", [[pd stringByReplacingOccurrencesOfString:@"\n" withString:@" "] UTF8String]);
            if (props) CFRelease(props);
        }
    }
    // /Users/Shared/rednavi-logdraws (looked at on every pass, so it can be made and removed while the client runs): the draws of the passes into display surfaces, with their buffers
    BOOL logPass = NO;
    if (direct) { static _Atomic unsigned budget; struct stat lst; if (rn_diag && stat("/Users/Shared/rednavi-logdraws", &lst) == 0) { if (atomic_fetch_add(&budget, 1) < 400) { logPass = YES; rn_log("logdraws: pass into IOSurface %u, %lu draws, clear %d", rp->tex[0]->surf ? (unsigned)IOSurfaceGetID(rp->tex[0]->surf) : (rp->tex[0]->parent && rp->tex[0]->parent->surf ? (unsigned)IOSurfaceGetID(rp->tex[0]->parent->surf) : 0u), (unsigned long)nd, rp->clear[0]); } } else atomic_store(&budget, 0); }
    int passFmts[8] = {0};                           // the RN_VK_ format of each target as the card has it (0: unknown, the pipeline's own is used)
    for (unsigned i = 0; i < rp->nt; i++) passFmts[i] = rn_vk_image_rnfmt(tg[i].image);
    const NSUInteger na = nd ? nd : 1;               // a pass without draws still runs: its clears are done
    rn_vk_draw *dr = calloc(na, sizeof(*dr));
    // Tables sized by what the pipelines of the pass use: 64 entries per stage and draw were 4 KB per draw of fresh pages from the kernel.
    size_t nargs = 1; unsigned nvb = 1;              // the arguments of all draws; the highest vertex buffer index, plus one
    for (RNDraw *d in rp->draws) { RedNaviMTLRenderPipelineState *p = d->pso; nargs += p->n[0] + p->n[1]; for (unsigned i = 0; i < p->nvlayout; i++) if (p->vlayout[i].binding >= nvb) nvb = p->vlayout[i].binding + 1; }
    rn_vk_arg *args = calloc(nargs, sizeof(*args)), *nextArg = args;
    rn_vk_vbuf *vbs = calloc(na * nvb, sizeof(*vbs));
    NSMutableArray *temps = rn_batch_keep();     // setBytes buffers stay alive until the batch has run (a freed one goes to the buffer cache and the next pass would overwrite it)
    NSString *bad = (dr && args && vbs) ? nil : @"out of memory";
    // setBytes data goes into the batch's reused host buffers, as a dispatch's does: a buffer of its own per binding and draw cost an allocation and a mapping in the kernel each,
    // and WebGL Aquarium in Brave ran at 1 frame per second. Once per pass, before the first binding.
    rn_vk_batch_bytes_begin(vk);
    for (NSUInteger k = 0; k < nd && !bad; k++) {
        RNDraw *d = rp->draws[k];
        RedNaviMTLRenderPipelineState *p = d->pso;
        rn_vk_arg *va = nextArg, *fa = va + p->n[0]; nextArg = fa + p->n[1];
        rn_vk_vbuf *vb = vbs + k * nvb;
        if (logPass || (rn_diag && getenv("RN_LOG_DRAWS"))) {
            char tb[400] = ""; int o = 0;
            for (int st = 0; st < 2; st++) for (int i = 0; i < RN_MTL_SLOTS; i++) if (d->texs[st][i] && o < 380) o += snprintf(tb + o, sizeof(tb) - o, " %c%d=%lux%lu/%lu%s", st ? 'f' : 'v', i, (unsigned long)d->texs[st][i]->w, (unsigned long)d->texs[st][i]->h, (unsigned long)d->texs[st][i]->pf, d->texs[st][i] == rp->tex[0] || d->texs[st][i]->parent == rp->tex[0] || (rp->tex[0]->parent && d->texs[st][i] == rp->tex[0]->parent) ? "(=target)" : "");
            char vl[200] = ""; int vo = 0;
            for (unsigned q = 0; q < p->nvattr && vo < 180; q++) vo += snprintf(vl + vo, sizeof(vl) - vo, " a%u=b%u+%u/f%u", p->vattr[q].location, p->vattr[q].binding, p->vattr[q].offset, p->vattr[q].format);
            for (unsigned q = 0; q < p->nvlayout && vo < 180; q++) vo += snprintf(vl + vo, sizeof(vl) - vo, " b%u:%u%s", p->vlayout[q].binding, p->vlayout[q].stride, p->vlayout[q].per_instance ? "i" : "v");
            rn_log("draw %lu: base instance %u, vertex input:%s", (unsigned long)k, d->baseInstance, vl);
            if (getenv("RN_LOG_ARRAYS") && d->texs[0][0] && d->texs[0][0]->texel == 4) {      // debugging: the first texels of vertex texture 0
                const uint32_t *tv = (const uint32_t *)rn_vk_image_staging(d->texs[0][0]->img); char tx[300] = ""; int to = 0;
                for (unsigned q = 0; q < 24 && q < d->texs[0][0]->w * d->texs[0][0]->h && to < 280; q++) to += snprintf(tx + to, sizeof(tx) - to, " %x", tv[q]);
                rn_log("draw %lu: vertex texture 0 (%lux%lu type %ld):%s", (unsigned long)k, (unsigned long)d->texs[0][0]->w, (unsigned long)d->texs[0][0]->h, (long)d->texs[0][0]->ttype, tx);
            }
            rn_log("draw %lu: pso %p %s + %s, prim %u, %u vertices from %u x %u instances%s, blend %d, viewport %d (%g %g %g %g) scissor %d (%u %u %u %u) cull %d, depth test %d write %d compare %u range %g %g, textures:%s", (unsigned long)k, p, p->names[0].UTF8String, p->names[1].UTF8String, d->prim, d->vertexCount, d->vertexStart, d->instanceCount, d->indexBuf ? " (indexed)" : "", p->blend[0].enabled, d->hasViewport, d->viewport[0], d->viewport[1], d->viewport[2], d->viewport[3], d->hasScissor, (unsigned)d->scissor[0], (unsigned)d->scissor[1], (unsigned)d->scissor[2], (unsigned)d->scissor[3], (int)d->cull, d->ds.depth_test, d->ds.depth_write, d->ds.depth_cmp, d->viewport[4], d->viewport[5], tb);
        }
        if ((logPass || (rn_diag && getenv("RN_LOG_DRAWS"))) && d->indexBuf && rn_bufp(d->indexBuf->b, 0)) {                                    // the indices of the draw, as the card will read them
            const uint8_t *ip = rn_vk_buffer_contents(d->indexBuf->b) + d->indexOffset;
            const unsigned isz = d->index32 ? 4 : 2;
            char ix[200] = ""; int io = 0;
            for (unsigned j = 0; j < d->vertexCount && j < 12 && io < 180; j++) { unsigned v = isz == 4 ? ((const uint32_t *)ip)[j] : ((const uint16_t *)ip)[j]; io += snprintf(ix + io, sizeof(ix) - io, " %u", v); }
            rn_log("  indices (%s, offset %llu, buffer %lu bytes, base vertex %d):%s", d->index32 ? "uint32" : "uint16", (unsigned long long)d->indexOffset, (unsigned long)d->indexBuf->len, d->baseVertex, ix);
            const uint32_t vs = p->nvlayout ? p->vlayout[0].stride : 0;       // the first vertices the draw reads from vertex buffer 0
            const uint64_t vo = d->offs[0][0] + (uint64_t)(uint32_t)d->baseVertex * vs;
            if (vs && d->bufs[0][0] && rn_bufp(d->bufs[0][0]->b, 0) && vo + 64 <= d->bufs[0][0]->len) {
                const uint32_t *vp = (const uint32_t *)((const uint8_t *)rn_vk_buffer_contents(d->bufs[0][0]->b) + vo);
                char vx[200] = ""; int xo = 0; for (unsigned j = 0; j < 16; j++) xo += snprintf(vx + xo, sizeof(vx) - xo, " %08x", vp[j]);
                rn_log("  vertices at the base vertex:%s", vx);
            }
        }
        if (logPass || (rn_diag && getenv("RN_LOG_BUFFERS"))) {                       // debugging: what is bound at every buffer index, with the first bytes
            for (int st = 0; st < 2; st++) for (int i = 0; i < RN_MTL_SLOTS; i++) {
                const uint8_t *bp = NULL; NSUInteger len = 0;
                if (d->bufs[st][i]) { bp = rn_bufp(d->bufs[st][i]->b, d->offs[st][i]); len = d->bufs[st][i]->len - d->offs[st][i]; }
                else if (d->bytesAt[st][i]) { bp = d->bytesAt[st][i].bytes; len = d->bytesAt[st][i].length; }
                if (!bp) continue;
                char hx[400] = ""; for (NSUInteger j = 0; j < len && j < 96; j++) snprintf(hx + 2 * j + j / 4, 4, "%02x ", bp[j]);
                char *sp; while ((sp = strchr(hx, ' '))) *sp = '_';
                rn_log("  %c buffer %d (offset %lu, %lu bytes left, %s): %s", st ? 'f' : 'v', i, (unsigned long)d->offs[st][i], (unsigned long)len, d->bufs[st][i] ? "buffer" : "setBytes", hx);
            }
        }
        rn_vk_render *r = [p renderForPrimitive:d->prim cull:d->cull clockwise:d->clockwise targets:passFmts count:rp->nt];
        if (!r) { bad = [NSString stringWithFormat:@"RADV has no pipeline for primitive type %u", d->prim]; break; }
        bad = rn_bind_args(dev, p->n[0], p->kind[0], p->mi[0], d->bufs[0], d->offs[0], d->bytesAt[0], d->texs[0], d->samps[0], va, temps, vk);
        if (!bad) bad = rn_bind_args(dev, p->n[1], p->kind[1], p->mi[1], d->bufs[1], d->offs[1], d->bytesAt[1], d->texs[1], d->samps[1], fa, temps, vk);
        for (unsigned i = 0; !bad && i < p->n[1]; i++)                    // [[color(n)]] inputs read the pass's render target n
            if ((p->kind[1][i] & 0xff) == RN_AIR_COLOR_INPUT) {
                const unsigned m = p->mi[1][i];
                if (m >= rp->nt) bad = [NSString stringWithFormat:@"the fragment function reads colour attachment %u, the pass has %u", m, rp->nt];
                else fa[i].image = tg[m].image;
            }
        for (unsigned i = 0; !bad && i < p->nvlayout; i++) {              // vertex buffers of the vertex descriptor, by buffer index
            const unsigned bi = p->vlayout[i].binding;
            if (d->bufs[0][bi]) { vb[bi] = (rn_vk_vbuf){d->bufs[0][bi]->b, d->offs[0][bi]}; continue; }
            if (d->bytesAt[0][bi]) {
                if (!rn_vk_batch_bytes(vk, CFDataGetBytePtr((__bridge CFDataRef)d->bytesAt[0][bi]), d->bytesAt[0][bi].length, &vb[bi].buffer, &vb[bi].offset)) continue;
                RedNaviMTLBuffer *t = [[RedNaviMTLBuffer alloc] initWithDevice:dev length:d->bytesAt[0][bi].length options:0];
                if (!t) { bad = @"no memory for vertex data"; break; }
                memcpy(rn_vk_buffer_contents(t->b), d->bytesAt[0][bi].bytes, d->bytesAt[0][bi].length);
                [temps addObject:t];
                vb[bi] = (rn_vk_vbuf){t->b, 0};
                continue;
            }
            bad = [NSString stringWithFormat:@"no vertex buffer bound at index %u", bi];
        }
        dr[k] = (rn_vk_draw){.pipe = r, .vbufs = vb, .has_blend_color = d->hasBlendColor, .vargs = va, .fargs = fa, .has_viewport = d->hasViewport, .has_scissor = d->hasScissor, .first_vertex = d->vertexStart, .vertex_count = d->vertexCount,
                             .instance_count = d->instanceCount, .first_instance = d->baseInstance};
        if (rn_skip_spv(p)) dr[k].instance_count = 0;   // debugging (RN_SKIP_SPV): a draw whose shaders are listed runs no instances
        if (d->indexBuf) { dr[k].index_buffer = d->indexBuf->b; dr[k].index_offset = d->indexOffset; dr[k].index32 = d->index32; dr[k].base_vertex = d->baseVertex; }
        dr[k].ds = d->ds;
        memcpy(dr[k].blend_color, d->blendColor, sizeof(dr[k].blend_color));
        memcpy(dr[k].viewport, d->viewport, sizeof(dr[k].viewport));
        memcpy(dr[k].scissor, d->scissor, sizeof(dr[k].scissor));
    }
    const uint64_t phv = mach_absolute_time();
    rn_vk_snap_small = g_pd_dir[0] && nd < 16 && tg[0].image && rp->tex[0] && rp->tex[0]->w == rp->tex[0]->h && (rp->tex[0]->w == 93 || rp->tex[0]->w == 137 || rp->tex[0]->w == 161 || rp->tex[0]->w == 174 || rp->tex[0]->w == 249 || rp->tex[0]->w == 256);
    rn_vk_snap_on = (g_pd_left > 0 && nd >= 16) || rn_vk_snap_small; rn_vk_snap_seq = g_pd_seq;   // pass capture running: snapshots of the target after some draws (rn_snap_write)
    BOOL onlyFills = NO;
    if (direct) {
        static int noskip = -1;      // experiment switch /Users/Shared/rednavi-noframeskip: every pass into a scanout surface is a frame
        if (noskip < 0) noskip = access("/Users/Shared/rednavi-noframeskip", F_OK) == 0;
        onlyFills = !noskip && (nd > 0 ? YES : (rp->nt > 0 && rp->clear[0]));     // every draw is looked at; a 0-draw clear pass is also not a finished frame
        for (NSUInteger k = 0; k < nd && onlyFills; k++) { RNDraw *dk = rp->draws[k]; onlyFills = dk->pso && dk->pso->names[1] && [dk->pso->names[1] hasPrefix:@"ColorFill"]; }
        if (!bad && directRoot && (onlyFills || (rp->nt > 0 && rp->clear[0])))
            rn_defer_before_overwrite(vk, directRoot);
    }
    rn_vk_depth_target dtv = {0};
    if (rp->depthTex) dtv = (rn_vk_depth_target){rp->depthTex->dep, rp->clearDepth, rp->depthValue, rp->clearStencil, rp->stencilValue};
    int rc = bad ? -1 : rn_vk_render_pass_ds(vk, tg, rp->nt, rp->depthTex ? &dtv : NULL, dr, (unsigned)nd);
    if (rc) { atomic_fetch_add(&g_pfail, 1); if (bad) { atomic_fetch_add(&g_pfailbad, 1); static int sb; if (sb++ < 10) rn_log("pass failed: %s", bad.UTF8String); } }
    { RedNaviMTLTexture *r0 = rp->nt ? (rp->tex[0]->parent ? rp->tex[0]->parent : rp->tex[0]) : NULL; if (r0 && r0->displayScan) { atomic_fetch_add(&g_pscan, 1); if (!direct) atomic_fetch_add(&g_pnodirect, 1); } }
    rn_vk_snap_on = 0; rn_vk_snap_small = 0;
    rn_ph(1, phv);
    if (!rc) rn_locator_note(rp, rp->tex[0]->parent ? rp->tex[0]->parent : rp->tex[0]);
    if (!bad && !rc) for (unsigned i = 0; i < rp->nt; i++)
        if (rp->resolve[i] && rp->resolve[i]->img && rp->tex[i]->img && !tg[i].resolve && rn_vk_batch_copy(vk, rp->tex[i]->img, rp->resolve[i]->img) != 0)   // a resolve from a texture of one sample is a copy
            rn_log("pass: resolve of attachment %u into %lux%lu format %lu failed (size or format differs from %lux%lu format %lu)", i, (unsigned long)rp->resolve[i]->w, (unsigned long)rp->resolve[i]->h, (unsigned long)rp->resolve[i]->pf, (unsigned long)rp->tex[i]->w, (unsigned long)rp->tex[i]->h, (unsigned long)rp->tex[i]->pf);
    if (!bad && !rc && rp->nt) {
        BOOL dump = rn_passdump_on();
        const BOOL smallPass = rp->tex[0] && (size_t)rp->tex[0]->w * rp->tex[0]->h < 40000;      // icon, glyph and menu passes (64x64, 160x64, 352x64 ...) have a budget of their own: they used up the main one before a window was drawn, but a tab or hover layer can be one of them
        if (dump && smallPass && g_pd_small-- <= 0) dump = NO;
        // The window shadow is made once, early (the first blur passes ran before the 160 passes of a capture were over): a pass into a square target of shadow size is captured when
        // the capture is armed even after the budget is spent, up to 120 of them.
        static int shadowLeft = 200;
        if (!dump && g_pd_dir[0] && shadowLeft > 0 && rp->tex[0] && rp->tex[0]->w == rp->tex[0]->h && (rp->tex[0]->w == 93 || rp->tex[0]->w == 137 || rp->tex[0]->w == 161 || rp->tex[0]->w == 174 || rp->tex[0]->w == 249 || rp->tex[0]->w == 256)) { dump = YES; shadowLeft--; }
        if (dump) { if (rp->nt > 1) rn_passdump_t1(rp, tg[1].image); rn_passdump(rp, tg[0].image, nd); if (smallPass) g_pd_left++; }      // a small pass is not counted against the main budget
    }
    if (direct && !rc) {         // a pass that only fills or clears the surface (CoreDisplay clears a surface before it draws into it) is not a finished frame; any other is, and goes to the scanout
        if (onlyFills) atomic_fetch_add(&g_pfill, 1);
        if (!onlyFills) {
            RedNaviMTLTexture *rt = rp->tex[0]->parent ? rp->tex[0]->parent : rp->tex[0];
            scanSrc = rn_display_vram(vk, rt); scanW = rt->w; scanH = rt->h; scanId = rt->surf ? IOSurfaceGetID(rt->surf) : 0;      // the frame is complete when the command buffer is: one copy into the scanout at its end
            directPasses++;
        }
    }
    if (!bad && !rc && rn_diag && getenv("RN_DUMP_PASSES") && rp->nt && rp->tex[0]->texel == 4 && rp->store[0]) {   // debugging: every pass's first target as a PNG in the directory named by the variable
        static unsigned seq;
        RedNaviMTLTexture *t = rp->tex[0];
        rn_vk_batch_sync(vk);                                           // the pass is only recorded; its pixels reach the host copy when the batch has run
        const uint8_t *src = rn_vk_image_staging(t->img);
        const size_t n = t->w * t->h;
        uint8_t *px = malloc(n * 4);
        for (size_t i = 0; i < n; i++) {                                // to RGBA; BGRA8 formats (80, 81) are swapped
            const BOOL bgra = t->pf == MTLPixelFormatBGRA8Unorm || t->pf == MTLPixelFormatBGRA8Unorm_sRGB;
            px[4 * i] = src[4 * i + (bgra ? 2 : 0)]; px[4 * i + 1] = src[4 * i + 1]; px[4 * i + 2] = src[4 * i + (bgra ? 0 : 2)]; px[4 * i + 3] = src[4 * i + 3];
        }
        CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
        CGDataProviderRef dp = CGDataProviderCreateWithData(NULL, px, n * 4, NULL);
        CGImageRef im = CGImageCreate(t->w, t->h, 8, 32, t->w * 4, cs, kCGImageAlphaLast | kCGBitmapByteOrderDefault, dp, NULL, false, kCGRenderingIntentDefault);
        NSString *path = [NSString stringWithFormat:@"%s/pass%02u_%lux%lu.png", getenv("RN_DUMP_PASSES"), seq++, (unsigned long)t->w, (unsigned long)t->h];
        CGImageDestinationRef dst = CGImageDestinationCreateWithURL((__bridge CFURLRef)[NSURL fileURLWithPath:path], CFSTR("public.png"), 1, NULL);
        if (dst) { CGImageDestinationAddImage(dst, im, NULL); CGImageDestinationFinalize(dst); CFRelease(dst); }
        CGImageRelease(im); CGDataProviderRelease(dp); CGColorSpaceRelease(cs); free(px);
    }
    free(dr); free(args); free(vbs);
    if (bad) [self fail:bad];
    else if (rc == 4) [self fail:@"a buffer offset is not a multiple of the storage buffer offset alignment, or beyond the buffer"];
    else if (rc == 5) [self fail:@"the render pipeline does not match the attachments of the pass"];
    else if (rc == 6) [self fail:@"a resource of the render pipeline is missing or cannot be used as bound"];
    else if (rc) { [self fail:[NSString stringWithFormat:@"render pass failed (%d)", rc]]; rn_log_failed_records(@[rp]); }
}
- (void)dealloc {
    static unsigned said;
    if (st < MTLCommandBufferStatusCommitted && records.count && said < 40) { said++; rn_log("command buffer released without commit: %lu records, status %ld, label %s", (unsigned long)records.count, (long)st, label_ ? label_.UTF8String : "-"); }
}
- (void)fail:(NSString *)why {
    rn_log("command buffer failed: %s", why.UTF8String);
    err = [NSError errorWithDomain:MTLCommandBufferErrorDomain code:MTLCommandBufferErrorInternal userInfo:@{NSLocalizedDescriptionKey: why}];
    st = MTLCommandBufferStatusError;
}
// The first version runs the recorded dispatches synchronously on the calling thread.
// One commit at a time: the Vulkan queue and command pool are the process's single ones and are not thread safe, and the textures and buffers a commit copies are shared with the others.
// Recursive: a completion handler may commit another command buffer.
- (void)commit { [self commitAsync:NO]; }
// Private (MPSGraph sends it to the command buffer under its MPSCommandBuffer): what was encoded so far is committed now, and the command buffer stays open for more work. The records
// go to a command buffer of their own, committed on the same serial queue, so they run before whatever this one commits later; the handlers stay with this one.
- (void)commitAndContinue {
    if (st >= MTLCommandBufferStatusCommitted || !records.count) return;
    RedNaviMTLCommandBuffer *part = [[RedNaviMTLCommandBuffer alloc] initWithQueue:queue device:dev];
    part->records = records; part->label_ = label_;
    records = [NSMutableArray new];
    [part commit];
}
// Private: AppleMetalOpenGLRenderer commits with it (it also keeps the buffer for the renderer's own bookkeeping, which needs nothing here).
- (void)commitAndHold { [self commitAsync:NO]; }
// Commit order is kept by one serial queue; the caller goes on while the card works. The completion handlers, the presents and the semaphore run at the end of the body, on the queue.
// A buffer that waits for an event runs on the caller's thread after the queue is drained: the signal may come from a buffer committed later by another thread, and the queue must not block on it.
- (void)commitAsync:(BOOL)wait {
    static dispatch_queue_t q; static dispatch_once_t once;
    dispatch_once(&once, ^{ q = dispatch_queue_create("rednavi.commit", getenv("RN_NO_COMMIT_QOS") ? DISPATCH_QUEUE_SERIAL : dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_USER_INTERACTIVE, 0)); dispatch_queue_set_specific(q, g_commit_key, g_commit_key, NULL); });
    if (st >= MTLCommandBufferStatusCommitted) return;
    commitT = rn_media_time();      // RN_SPAN_EACH: how long the body waited on the queue
    const BOOL onQueue = dispatch_get_specific(g_commit_key) == g_commit_key;
    BOOL waits = NO;
    // A wait that an earlier signal on this queue (or the CPU) already covers cannot block the queue: the command buffer goes on the queue like any other and the CPU does not wait for the card
    // to be idle (ANGLE's Metal backend waits on an event in nearly every command buffer; run inline each of them kept the browser's main thread idle during the card's work). Switch
    // /Users/Shared/rednavi-syncwaits brings back the inline run.
    static int syncWaits = -1; if (syncWaits < 0) syncWaits = rn_is_ws() || access("/Users/Shared/rednavi-syncwaits", F_OK) == 0;   // WindowServer keeps the inline run until it has been tested there
    for (id rec in records) if ([rec isKindOfClass:[RNEventOp class]]) {
        RNEventOp *o = rec;
        if (![o->event isKindOfClass:[RedNaviMTLSharedEvent class]]) { if (o->wait) waits = YES; continue; }
        RedNaviMTLSharedEvent *ev = (RedNaviMTLSharedEvent *)o->event;
        if (!o->wait) { uint64_t c = atomic_load(&ev->committed); while (c < o->value && !atomic_compare_exchange_weak(&ev->committed, &c, o->value)) {} }
        else if (syncWaits || (o->value > atomic_load(&ev->committed) && o->value > ev.signaledValue)) waits = YES;
    }
    void (^run)(void) = ^{
        static NSRecursiveLock *lock; static dispatch_once_t o2;
        dispatch_once(&o2, ^{ lock = [NSRecursiveLock new]; });
        const uint64_t t0 = mach_absolute_time();
        uint64_t sp[8], sf = 0, spasses = 0;
        if (rn_diag) { for (int i = 0; i < 8; i++) sp[i] = atomic_load(&g_ph[i]); sf = __atomic_load_n(&rn_vk_fence_ticks, __ATOMIC_RELAXED); spasses = atomic_load(&g_passes); }
        runT = rn_media_time();
        [lock lock];
        lockedT = rn_media_time();
        [self commitBody];
        [lock unlock];
        if (rn_diag) {      // a command buffer that took more than 12 ms: where the time went (render passes, vulkan, card wait, surfaces in, caller buffers, pipelines, handlers), in ms
            static mach_timebase_info_data_t tb2; static int said; if (!tb2.denom) mach_timebase_info(&tb2);
            const double tot = (double)(mach_absolute_time() - t0) * tb2.numer / tb2.denom / 1e6;
            if (tot > 12.0 && said++ < 3000) {
                double d[8]; for (int i = 0; i < 8; i++) d[i] = (double)(atomic_load(&g_ph[i]) - sp[i]) * tb2.numer / tb2.denom / 1e6;
                rn_log("slow commit %.1f ms: %llu passes %.1f (vulkan %.1f, card wait %.1f), surfaces in %.1f, caller buffers %.1f, pipelines %.1f, handlers %.1f", tot, (unsigned long long)(atomic_load(&g_passes) - spasses), d[0], d[1], (double)(__atomic_load_n(&rn_vk_fence_ticks, __ATOMIC_RELAXED) - sf) * tb2.numer / tb2.denom / 1e6, d[3], d[4], d[5], d[6]);
            }
        }
        {   // The recorded passes and draws (some thousand objects for a busy frame) are freed on a queue of their own: freeing them was a seventh of this thread's time in a browser's stress test.
            // Nothing reads the records after the body. Switch /Users/Shared/rednavi-syncfree frees them here as before.
            static int inl = -1; static dispatch_queue_t fq; static dispatch_once_t fo;
            dispatch_once(&fo, ^{ inl = access("/Users/Shared/rednavi-syncfree", F_OK) == 0; fq = dispatch_queue_create("rednavi.recfree", dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_UTILITY, 0)); });
            if (!inl && records.count) { NSMutableArray *dead = records; records = [NSMutableArray new]; dispatch_async(fq, ^{ [dead removeAllObjects]; }); }
        }
        rn_commit_stats(mach_absolute_time() - t0);
    };
    if (onQueue) { run(); return; }
    if (waits) { dispatch_sync(q, ^{}); run(); return; }
    // RN_INLINE_COMMIT: with nothing queued, the body runs on the committing thread (the hop to the queue's thread cost about 0.15 ms per command buffer, more than the card's work in
    // Geekbench's image workloads). Not in WindowServer. The commit then returns when the card is done.
    static _Atomic int pending; static int inl = -1, linger = -1; if (inl < 0) inl = getenv("RN_INLINE_COMMIT") != NULL && !rn_is_ws();
    if (inl) {
        int z = 0;
        if (atomic_compare_exchange_strong(&pending, &z, 1)) { st = MTLCommandBufferStatusCommitted; run(); atomic_fetch_sub(&pending, 1); return; }
    }
    // RN_COMMIT_LINGER_US: after a body the queue's thread waits that long for the next commit before it gives the thread back: a command buffer committed meanwhile runs on the
    // same thread at once, without the wake of a parked thread (about 0.15 ms per command buffer in Geekbench's image workloads). Not in WindowServer.
    if (linger < 0) { const char *e = getenv("RN_COMMIT_LINGER_US"); linger = e && !rn_is_ws() ? atoi(e) : 0; }
    atomic_fetch_add(&pending, 1);
    {   void (^r0)(void) = run;
        run = ^{ r0();
            if (atomic_fetch_sub(&pending, 1) == 1 && linger > 0) {
                const uint64_t end = mach_absolute_time() + (uint64_t)linger * 1000;      // nanoseconds: the timebase is 1/1 on Intel
                while (!atomic_load(&pending) && mach_absolute_time() < end) __builtin_ia32_pause();
            }
        };
    }
    {   // the textures are in use from now until the body has run: host accesses to them wait (rn_tex_wait_idle)
        NSMutableOrderedSet<RedNaviMTLTexture *> *used = [NSMutableOrderedSet orderedSet];
        [self eachTexture:^(RedNaviMTLTexture *t, BOOL written) { if (t) [used addObject:t->parent ? t->parent : t]; }];
        for (RedNaviMTLTexture *t in used) atomic_fetch_add(&t->queued_, 1);
        queuedTex = used.array;
        {   // An IOSurface counts as in use (IOSurfaceIsInUse) from the commit until the body has run, as it does for Apple's own GPU drivers, so that a client does not draw its next frame into a
            // surface that is still waiting to be read. Switch /Users/Shared/rednavi-nousecount turns it off.
            static int on = -1;
            if (on < 0) on = access("/Users/Shared/rednavi-nousecount", F_OK) != 0;
            if (on) for (RedNaviMTLTexture *t in queuedTex) if (t->surf) IOSurfaceIncrementUseCount(t->surf);
            useCounted = on;
        }
    }
    st = MTLCommandBufferStatusCommitted;       // visible at once; the body sets the final state
    dispatch_async(q, run);
    {   // Experiment switch /Users/Shared/rednavi-synccommit: every commit returns only when its body has run, so that nothing the client does after the commit (reusing a buffer, drawing into a surface)
        // can happen before the card has read what the commit referenced.
        static int sync = -1;
        if (sync < 0) sync = access("/Users/Shared/rednavi-synccommit", F_OK) == 0;
        if (sync) wait = YES;
    }
    if (wait) [self rn_waitCompleted];
}
// Every texture the records use, with whether the record writes it. A slot that has the texture of the draw before is not reported again: a browser's pass has thousands of draws that differ
// in little, and a block call for each of their 62 slots, several times per command buffer, was a fifth of the commit (2026-12-23).
- (void)eachTexture:(void (^)(RedNaviMTLTexture *, BOOL))note {
    for (id rec in records) [self eachTextureOf:rec note:note];
}
// The kernel reads this texture and cannot write it: its usage flags alone would count it as written, and its old pixels would then go back over what another texture wrote to the same surface.
static BOOL rn_only_sampled(RedNaviMTLComputePipelineState *p, unsigned slot) {
    BOOL sampled = NO;
    if (p) for (unsigned i = 0; i < p->nbind; i++) if (p->metalIndex[i] == slot) {
        const unsigned k = p->kind[i] & 0xff;
        if (k == RN_VK_STORAGE_IMAGE) return NO;
        if (k == RN_VK_SAMPLED_IMAGE) sampled = YES;
    }
    return sampled;
}
- (void)eachTextureOf:(id)rec note:(void (^)(RedNaviMTLTexture *, BOOL))note { [self eachTextureOf:rec draws:YES note:note]; }
- (void)eachTextureOf:(id)rec draws:(BOOL)draws note:(void (^)(RedNaviMTLTexture *, BOOL))note {      // draws NO: without the textures the draws sample, for callers that look for written ones
        if ([rec isKindOfClass:[RNRenderPass class]]) {
            RNRenderPass *rp = rec;
            for (unsigned i = 0; i < rp->nt; i++) { note(rp->tex[i], rp->store[i]); if (rp->resolve[i]) note(rp->resolve[i], YES); }
            if (!draws) return;
            __unsafe_unretained RNDraw *pv = nil;
            for (__unsafe_unretained RNDraw *dw in rp->draws) {
                for (int s2 = 0; s2 < 2; s2++) for (int i = 0; i < RN_MTL_SLOTS; i++) { __unsafe_unretained RedNaviMTLTexture *t = dw->texs[s2][i]; if (t && !(pv && pv->texs[s2][i] == t)) note(t, NO); }
                pv = dw;
            }
        } else if ([rec isKindOfClass:[RNEventOp class]]) {
            // no textures
        } else if ([rec isKindOfClass:[RNBlit class]]) {
            RNBlit *bl = rec;
            note(bl->st, NO);
            note(bl->dt, YES);
        } else {
            RNDispatch *dp = rec;
            for (int i = 0; i < RN_MTL_SLOTS; i++) note(dp->texs[i], dp->texs[i] && (dp->texs[i]->usage_ & MTLTextureUsageShaderWrite) && !rn_only_sampled(dp->pso, (unsigned)i));
        }
}
// The buffers the draws of a pass have bound (index: the index buffers too), without the repeats of the draw before in the same slot.
static void rn_pass_buffers(RNRenderPass *rp, BOOL index, void (^note)(RedNaviMTLBuffer *)) {
    __unsafe_unretained RNDraw *pv = nil;
    for (__unsafe_unretained RNDraw *dw in rp->draws) {
        for (int s = 0; s < 2; s++) for (int i = 0; i < RN_MTL_SLOTS; i++) { __unsafe_unretained RedNaviMTLBuffer *b = dw->bufs[s][i]; if (b && !(pv && pv->bufs[s][i] == b)) note(b); }
        if (index && dw->indexBuf && !(pv && pv->indexBuf == dw->indexBuf)) note(dw->indexBuf);
        pv = dw;
    }
}
- (void)commitBody {
    if ((rn_diag && getenv("RN_LOG_BUFFERS"))) rn_log("commit: command buffer %p, %lu records, thread %p", self, (unsigned long)records.count, (void *)pthread_self());
    if (ran) return;
    ran = YES;
    {   static dispatch_once_t swonce;       // which experiment switches this process runs with, so that what is seen on the screen can be tied to a configuration
        dispatch_once(&swonce, ^{
            static const char *const sw[] = {"nodirectscan", "nozerocopy", "fullbarrier", "noframeskip", "nopool", "passsubmit", "yuvgrey", "nodefer", "dcc"};
            char line[160] = ""; char path[64];
            for (unsigned i = 0; i < sizeof(sw) / sizeof(*sw); i++) { snprintf(path, sizeof(path), "/Users/Shared/rednavi-%s", sw[i]); if (access(path, F_OK) == 0) { strlcat(line, " ", sizeof(line)); strlcat(line, sw[i], sizeof(line)); } }
            rn_log("experiment switches:%s; RADV_DEBUG=%s", line[0] ? line : " none", getenv("RADV_DEBUG") ? getenv("RADV_DEBUG") : "(unset)");
        });
    }
    st = MTLCommandBufferStatusCommitted;
    rn_vk *vk = rn_vk_shared();
    if (!vk) [self fail:@"RADV is not available"];
    // IOSurface-backed textures: what the surface holds goes to the images first, what the command buffer wrote goes back to the surface afterwards
    NSMutableOrderedSet<RedNaviMTLTexture *> *surfUsed = [NSMutableOrderedSet orderedSet], *surfWritten = [NSMutableOrderedSet orderedSet];
    void (^note)(RedNaviMTLTexture *, BOOL) = ^(RedNaviMTLTexture *t, BOOL written) {
        if (t && t->parent) t = t->parent;       // a view shares its root's storage and host copy: the root is what is synchronised (a view has none of the buffer fields and not the plane)
        if (!t || (!t->surf && !t->srcBuf && !t->srcRaw)) return;
        // A CoreDisplay scanout surface lives on the card with direct scanout (its pixels are the card copy, never the IOSurface's memory): copying it in and out of the IOSurface at every command
        // buffer moves 8 MB each way for nothing. Its host copy goes stale, as it does in the display's own path.
        if (t->displayScan && rn_scanout_image(rn_vk_shared(), t->surf ? (uint32_t)IOSurfaceGetID(t->surf) : 0u, t->w, t->h)) return;
        [surfUsed addObject:t];
        if (written) [surfWritten addObject:t];
    };
    [self eachTexture:note];
    if (rn_is_ws() || !surfWritten.count) [self publishScheduled];     // WindowServer composes and shows by itself: it keeps the early publication
    { const uint64_t ph3 = mach_absolute_time(); for (RedNaviMTLTexture *t in surfUsed) { if (!rn_cardcopy(t)) [t syncFromSurface]; if (!t->srcBuf) [t syncFromBuffer]; } rn_ph(3, ph3); }
    {   // /Users/Shared/rednavi-trace: what each command buffer draws (a client such as WindowServer has no environment to set)
        struct stat tst;
        if (rn_diag && stat("/Users/Shared/rednavi-trace", &tst) == 0)
            for (id rec in records) {
                if ([rec isKindOfClass:[RNRenderPass class]]) {
                    RNRenderPass *rp = rec;
                    for (unsigned i = 0; i < rp->nt; i++) {
                        RedNaviMTLTexture *t = rp->tex[i];
                        rn_log("trace: pass target %u: %lux%lu format %lu%s, %lu draws, %s%s, clear %.2f %.2f %.2f %.2f", i, (unsigned long)t->w, (unsigned long)t->h, (unsigned long)t->pf, t->surf ? " (IOSurface)" : "",
                               (unsigned long)rp->draws.count, rp->clear[i] ? "cleared" : "loaded", rp->store[i] ? ", stored" : "", rp->clearColor[i][0], rp->clearColor[i][1], rp->clearColor[i][2], rp->clearColor[i][3]);
                    }
                    static unsigned said;
                    if (said < 120) {   // what the draws sample: size, format, and how many of 4096 sampled texels of the host copy are not zero
                        said++;
                        for (RNDraw *dw in rp->draws) rn_log("trace:   draw %s / %s: %u vertices x %u instances", dw->pso && dw->pso->names[0] ? [dw->pso->names[0] UTF8String] : "-", dw->pso && dw->pso->names[1] ? [dw->pso->names[1] UTF8String] : "-", dw->vertexCount, dw->instanceCount);
                        for (RNDraw *dw in rp->draws) for (int st = 0; st < 2; st++) for (int ti = 0; ti < RN_MTL_SLOTS; ti++) {
                            RedNaviMTLTexture *t = dw->texs[st][ti];
                            if (!t) continue;
                            unsigned nz = 0; uint32_t v0 = 0;
                            const uint8_t *sp = t->img ? rn_vk_image_staging(t->img) : NULL;
                            if (sp && t->texel == 4 && t->w && t->h) for (unsigned i = 0; i < 4096; i++) { size_t yy = ((size_t)i * 2654435761u) % t->h, xx = ((size_t)i * 40503u) % t->w; uint32_t px = *(const uint32_t *)(sp + (yy * t->w + xx) * 4); if (px) nz++; if (i == 0) v0 = px; }
                            rn_log("trace:   draw samples %c%d: %lux%lu fmt %lu type %ld%s, %u of 4096 nonzero (first %08x)", st ? 'f' : 'v', ti, (unsigned long)t->w, (unsigned long)t->h, (unsigned long)t->pf, (long)t->ttype, t->surf ? " IOSurface" : "", nz, v0);
                        }
                    }
                } else if ([rec isKindOfClass:[RNBlit class]]) rn_log("trace: blit");
                else if ([rec isKindOfClass:[RNDispatch class]]) rn_log("trace: compute dispatch");
            }
    }
    if ((rn_diag && getenv("RN_LOG_BUFFERS")))
        for (id rec in records) if ([rec isKindOfClass:[RNRenderPass class]]) {
            RNRenderPass *rp = rec;
            for (RNDraw *dw in rp->draws) if (dw->bufs[0][1] && rn_bufp(dw->bufs[0][1]->b, 0)) {
                const uint8_t *bp = (const uint8_t *)rn_vk_buffer_contents(dw->bufs[0][1]->b) + dw->offs[0][1];
                char hx[100] = ""; for (int j = 0; j < 32; j++) snprintf(hx + 2 * j, 4, "%02x", bp[j]);
                rn_log("  commit start: buffer %p offset %lu: %s", dw->bufs[0][1], (unsigned long)dw->offs[0][1], hx);
            }
        }
    NSMutableSet *noCopyUsed = [NSMutableSet set];
    {   // the buffers made over caller memory that this command buffer touches
        void (^nb)(RedNaviMTLBuffer *) = ^(RedNaviMTLBuffer *bf) { if (bf && bf->userPtr) [noCopyUsed addObject:bf]; };
        for (id rec in records) {
            if ([rec isKindOfClass:[RNRenderPass class]]) rn_pass_buffers(rec, YES, nb);
            else if ([rec isKindOfClass:[RNDispatch class]]) { for (int i = 0; i < RN_MTL_SLOTS; i++) nb(((RNDispatch *)rec)->bufs[i]); }
            else if ([rec isKindOfClass:[RNBlit class]]) { nb(((RNBlit *)rec)->sb); nb(((RNBlit *)rec)->db); }
        }
    }
    { const uint64_t ph4i = mach_absolute_time(); [RedNaviMTLBuffer syncNoCopy:noCopyUsed in:YES]; rn_ph(4, ph4i); }
    static atomic_ullong srcSeq; unsigned long long srcId = 0;
    NSString *srcUsed = rn_srclib_used(records);
    if (srcUsed && atomic_load(&srcSeq) < 20) { srcId = atomic_fetch_add(&srcSeq, 1) + 1; rn_log("srclib: command buffer %llu submits: %s", srcId, srcUsed.UTF8String); }
    { static int tr = -1; if (tr < 0) tr = getenv("RN_CB_TRACE") != NULL; if (tr && records.count) rn_log("cb %p:%s", self, rn_records_desc(records).UTF8String); }
    if (vk) { rn_vk_batch_begin(vk); double a, b; rn_vk_gpu_span(vk, &a, &b); }   // spans of earlier submits are not this command buffer's
    hostStart = rn_media_time();
    { static int us = -1; if (us < 0) { const char *e = getenv("RN_DIAG_BODY_US"); us = e ? atoi(e) : 0; } if (us > 0) usleep((useconds_t)us); }   // diagnostic only: is the commit body timed
    if (rn_msd_check()) {   // RN_MSD_CHECK: small Managed buffers in device VRAM whose CPU copy changed without didModifyRange (RN_MSD_FIX sends the whole copy then)
        NSMutableSet *seen = [NSMutableSet set];
        void (^ck)(RedNaviMTLBuffer *) = ^(RedNaviMTLBuffer *bf) {
            if (!bf || !bf->managedDev_ || !bf->shadow_ || !bf->shHashed_ || bf->len > (2u << 20) || [seen containsObject:bf]) return;
            [seen addObject:bf];
            const uint64_t h = rn_fnv64(bf->shadow_, bf->len);
            if (bf->declared_) { bf->declared_ = NO; bf->shHash_ = h; return; }
            if (h == bf->shHash_) return;
            static _Atomic unsigned said; if (atomic_fetch_add(&said, 1) < 200) fprintf(stderr, "rnmsd undeclared CPU write: buffer %p, %lu bytes\n", bf, (unsigned long)bf->len);
            bf->shHash_ = h;
            if (getenv("RN_MSD_FIX")) { [bf didModifyRange:NSMakeRange(0, bf->len)]; bf->declared_ = NO; }
        };
        for (id rec in records) {
            if ([rec isKindOfClass:[RNRenderPass class]]) rn_pass_buffers(rec, NO, ck);
            else if ([rec isKindOfClass:[RNDispatch class]]) { for (int i = 0; i < RN_MTL_SLOTS; i++) ck(((RNDispatch *)rec)->bufs[i]); }
            else if ([rec isKindOfClass:[RNBlit class]]) { ck(((RNBlit *)rec)->sb); ck(((RNBlit *)rec)->db); }
        }
    }
    if (vk) { [RedNaviMTLBuffer rn_flushDirty:nil]; }   // what the CPU announced goes to the card before anything reads it
    for (RedNaviMTLTexture *t in surfUsed) if (t->srcBuf) [t rn_bufferToImage:YES];   // textures over buffers go in inside the batch: on the card
    BOOL blitRec = NO;                          // a blit may still be only recorded: a render pass can read buffers on the CPU
    NSMutableOrderedSet *toSync = [NSMutableOrderedSet new];      // Managed buffers in VRAM named by synchronizeResource: read back once the batch has run
    // The surfaces with a VRAM image go into their VRAM images at the start of a batch, and what was written goes back at its end, in the same submit
    NSMutableOrderedSet<RedNaviMTLTexture *> *shadowDirty = [NSMutableOrderedSet orderedSet], *shadowEarly = [NSMutableOrderedSet orderedSet];
    if (vk) rn_shadow_load(vk, surfUsed);
    {   // the Managed buffers in VRAM the card may write in this command buffer: their next synchronizeResource reads them back (rn_synchronized)
        void (^mt)(RedNaviMTLBuffer *) = ^(RedNaviMTLBuffer *bf) { if (bf && bf->managedDev_) atomic_store(&bf->cardTouched_, YES); };
        for (id rec in records) {
            if ([rec isKindOfClass:[RNRenderPass class]]) rn_pass_buffers(rec, NO, mt);
            else if ([rec isKindOfClass:[RNDispatch class]]) { for (int i = 0; i < RN_MTL_SLOTS; i++) mt(((RNDispatch *)rec)->bufs[i]); }
            else if ([rec isKindOfClass:[RNBlit class]]) { if (((RNBlit *)rec)->kind != 6) mt(((RNBlit *)rec)->db); }
            [self eachTextureOf:rec draws:NO note:^(RedNaviMTLTexture *t, BOOL written) { RedNaviMTLTexture *r = t && t->parent ? t->parent : t; if (written && r) mt(r->srcBuf); }];
        }
    }
    const BOOL siblings = rn_shadow_has_siblings(surfUsed);      // rare: without two textures over one surface the draws need no look at their textures
    for (id rec in records) {
        if (st == MTLCommandBufferStatusError) break;
        if (vk && siblings) [self eachTextureOf:rec note:^(RedNaviMTLTexture *t, BOOL written) { RedNaviMTLTexture *r = t && t->parent ? t->parent : t; if (r && rn_cardcopy(r)) rn_shadow_siblings(vk, r, surfUsed, shadowDirty, shadowEarly); }];
        [self eachTextureOf:rec draws:NO note:^(RedNaviMTLTexture *t, BOOL written) { RedNaviMTLTexture *r = t && t->parent ? t->parent : t; if (written && r && rn_cardcopy(r)) [shadowDirty addObject:r]; }];
        if ([rec isKindOfClass:[RNRenderPass class]]) { if (blitRec && vk) { rn_vk_batch_sync(vk); blitRec = NO; } atomic_fetch_add(&g_passes, 1); const uint64_t ph0 = mach_absolute_time(); { static __thread char pkn[56]; RNRenderPass *pr_ = (RNRenderPass *)rec; if (pr_->nt && pr_->tex[0]) { RedNaviMTLTexture *t_ = pr_->tex[0]->parent ? pr_->tex[0]->parent : pr_->tex[0]; RNDraw *d_ = pr_->draws.count ? pr_->draws[0] : nil; snprintf(pkn, sizeof pkn, "%lux%lu%s %.30s", (unsigned long)t_->w, (unsigned long)t_->h, t_->displayScan ? "S" : "", d_ && d_->pso && d_->pso->names[1] ? d_->pso->names[1].UTF8String : "-"); rn_vk_prof_name = pkn; } } [self runRenderPass:rec]; rn_vk_prof_name = NULL; rn_ph(0, ph0); rn_passkind_note((RNRenderPass *)rec, mach_absolute_time() - ph0); continue; }
        if ([rec isKindOfClass:[RNBlit class]] && ((RNBlit *)rec)->kind == 6) { [toSync addObject:((RNBlit *)rec)->db]; continue; }
        if ([rec isKindOfClass:[RNBlit class]]) { const int bk = ((RNBlit *)rec)->kind; NSString *why = rn_run_blit(rec); if (why) [self fail:why]; if (bk == 1 || bk == 3 || bk == 4) blitRec = YES; continue; }
        if ([rec isKindOfClass:[RNEventOp class]]) {
            RNEventOp *o = rec;
            if (![o->event isKindOfClass:[RedNaviMTLSharedEvent class]]) { [self fail:@"an event that is not from RedNavi"]; break; }
            // the batch ends first: a signal must not run ahead of the work before it, and a wait must not hold the card lock
            if (vk) rn_shadow_store(vk, shadowDirty);
            { const int br = vk ? rn_vk_batch_end(vk) : 0; if (br) { [self fail:[NSString stringWithFormat:@"render passes failed (%d)", br]]; rn_log_failed_records(records); } [rn_batch_keep() removeAllObjects]; }
            if (st != MTLCommandBufferStatusError) { rn_seed_bump_early(shadowEarly, shadowDirty); rn_seed_bump(surfWritten, shadowDirty); [shadowDirty removeAllObjects]; }
            for (RedNaviMTLBuffer *x in toSync) [x rn_synchronized];     // before a signal lets the CPU look
            [toSync removeAllObjects];
            if (!o->wait && st != MTLCommandBufferStatusError) for (RedNaviMTLTexture *t in surfWritten) if (!rn_cardcopy(t)) [t syncToSurface];     // whoever waits for the signal reads the surfaces too
            BOOL got = YES;
            if (!o->wait) { if (o->event.signaledValue < o->value) o->event.signaledValue = o->value; }
            else got = [o->event waitFor:o->value timeoutMS:10000];
            if (vk) { rn_vk_batch_begin(vk); [RedNaviMTLBuffer rn_flushDirty:nil]; rn_shadow_load(vk, surfUsed); }   // also what was announced while we waited
            if (!got) [self fail:[NSString stringWithFormat:@"waiting for an event to reach %llu timed out after 10 s (it is at %llu)", o->value, o->event.signaledValue]];
            continue;
        }
        RNDispatch *d = rec;
        RedNaviMTLComputePipelineState *p = d->pso;
        rn_vk_arg av[RN_VK_MAX_BINDINGS];
        memset(av, 0, sizeof(av));
        NSMutableArray *temps = [NSMutableArray new];       // buffers made from setBytes data, alive until the dispatch is done
        rn_vk_batch_bytes_begin(vk);
        rn_use_argument_buffer_textures(d);                  // the textures the argument buffers bound here point to (rn_mtl3_argbuf.inc)
        NSString *bad = rn_bind_args(dev, p->nbind, p->kind, p->metalIndex, d->bufs, d->offs, d->bytesAt, d->texs, d->samps, av, temps, vk);
        if (bad) { [self fail:bad]; break; }
        const uint32_t groups[3] = {(uint32_t)d->groups.width, (uint32_t)d->groups.height, (uint32_t)d->groups.depth};
        const uint32_t local[3] = {(uint32_t)d->tpt.width, (uint32_t)d->tpt.height, (uint32_t)d->tpt.depth};
        const uint32_t grid[3] = {(uint32_t)d->threads.width, (uint32_t)d->threads.height, (uint32_t)d->threads.depth};
        // RN_PROBE_DUMP=a,b: the first two dispatches of those kernels run in a submit of their own, with every buffer written to /tmp/rnprobe/<kernel>-<n>/ before (pre_i) and after (post_i)
        static const char *pd; static dispatch_once_t pdo; dispatch_once(&pdo, ^{ pd = getenv("RN_PROBE_DUMP"); });
        char pdir[256] = "";
        if (pd && p->fname && strstr(pd, p->fname.UTF8String)) {
            static NSMutableDictionary *cnt; static dispatch_once_t co; dispatch_once(&co, ^{ cnt = [NSMutableDictionary dictionary]; });
            int k; @synchronized (cnt) { k = [cnt[p->fname] intValue]; cnt[p->fname] = @(k + 1); }
            if (k < 2) {
                snprintf(pdir, sizeof(pdir), "/tmp/rnprobe/%s-%d", p->fname.UTF8String, k);
                mkdir("/tmp/rnprobe", 0755); mkdir(pdir, 0755);
                rn_vk_batch_sync(vk);
                char fn[320]; FILE *mf; snprintf(fn, sizeof(fn), "%s/meta.txt", pdir);
                if ((mf = fopen(fn, "w"))) {
                    fprintf(mf, "groups %u %u %u\nlocal %u %u %u\ngrid %u %u %u\ndyn %d\n", groups[0], groups[1], groups[2], local[0], local[1], local[2], grid[0], grid[1], grid[2], (int)p->dyn);
                    for (unsigned i = 0; i < RN_TG_SLOTS; i++) if (p->tgBuilt[i]) fprintf(mf, "tg %u %u\n", i, p->tgBuilt[i]);
                    rn_probe_write_fcs(mf, p->src);                     // the function constants the kernel was specialized with
                    for (unsigned i = 0; i < RN_MTL_SLOTS; i++) {
                        if (d->bufs[i]) fprintf(mf, "buf %u %lu %lu %p\n", i, (unsigned long)d->offs[i], (unsigned long)d->bufs[i]->len, (__bridge void *)d->bufs[i]);
                        if (d->bytesAt[i]) { fprintf(mf, "bytes %u %lu\n", i, (unsigned long)d->bytesAt[i].length); snprintf(fn, sizeof(fn), "%s/bytes_%u.bin", pdir, i); [d->bytesAt[i] writeToFile:@(fn) atomically:NO]; }
                        if (d->texs[i]) {                               // a texture: its description and the host copy of level 0 (tex_i.bin)
                            RedNaviMTLTexture *t = d->texs[i]->parent ? d->texs[i]->parent : d->texs[i];
                            fprintf(mf, "tex %u %lux%lux%lu pf %lu levels %lu usage %lu texel %u srcbuf %d img %d\n", i, (unsigned long)t->w, (unsigned long)t->h, (unsigned long)t->d,
                                    (unsigned long)d->texs[i]->pf, (unsigned long)t->levels_, (unsigned long)t->usage_, t->texel, t->srcBuf != nil, t->img != NULL);
                            if (t->img && rn_vk_image_staging(t->img)) {
                                snprintf(fn, sizeof(fn), "%s/tex_%u.bin", pdir, i);
                                FILE *tf = fopen(fn, "wb");
                                if (tf) { fwrite(rn_vk_image_staging(t->img), 1, (size_t)rn_vk_image_row_bytes(t->img) * t->h, tf); fclose(tf); }
                            }
                        }
                    }
                    fclose(mf);
                }
                for (unsigned i = 0; i < RN_MTL_SLOTS; i++) if (d->bufs[i]) { snprintf(fn, sizeof(fn), "%s/pre_%u.bin", pdir, i); rn_probe_write_buf(vk, d->bufs[i], fn); }
            } else pdir[0] = 0;
        }
        // textures made inside buffers: the buffer's rows in before, the rows a kernel wrote back into the buffer after (rn_bufferToImage)
        RedNaviMTLTexture *overBuf[RN_MTL_SLOTS]; BOOL overW[RN_MTL_SLOTS]; unsigned nOver = 0;
        for (unsigned i = 0; i < p->nbind; i++) {
            const int kd = p->kind[i] & 0xff; const unsigned m = p->metalIndex[i];
            if ((kd != RN_VK_SAMPLED_IMAGE && kd != RN_VK_STORAGE_IMAGE) || m >= RN_MTL_SLOTS || !d->texs[m]) continue;
            RedNaviMTLTexture *t = d->texs[m]->parent ? d->texs[m]->parent : d->texs[m];
            if (!t->srcBuf) continue;
            unsigned j = 0; while (j < nOver && overBuf[j] != t) j++;
            if (j == nOver) { overBuf[nOver] = t; overW[nOver] = NO; nOver++; }
            if (kd == RN_VK_STORAGE_IMAGE) overW[j] = YES;
        }
        static int dsyncEnv = -1, dsyncFile = -1; if (dsyncEnv < 0) { dsyncEnv = getenv("RN_DISP_SYNC") != NULL; dsyncFile = getenv("RN_DISP_SYNC_FILE") != NULL; }
        struct stat dst; const int dsync = dsyncEnv || (dsyncFile && stat("/Users/Shared/rn-dispsync", &dst) == 0);   // RN_DISP_SYNC_FILE: on while that file exists. Debugging: each dispatch on its own, with its wall time (texture views of buffers included) to stderr
        uint64_t dt0 = 0; if (dsync) { rn_vk_batch_sync(vk); dt0 = mach_absolute_time(); }
        for (unsigned j = 0; j < nOver; j++) [overBuf[j] rn_bufferToImage:YES];
        rn_vk_prof_name = p->fname.UTF8String;
        int rc = p->dyn ? rn_vk_dispatch_threads(vk, p->c, av, grid, local) : rn_vk_dispatch(vk, p->c, av, d->pushLen ? d->push : NULL, groups, local);
        if (!rc) for (unsigned j = 0; j < nOver; j++) if (overW[j]) [overBuf[j] rn_imageToBuffer:YES];
        if (dsync) { rn_vk_batch_sync(vk); mach_timebase_info_data_t tb; mach_timebase_info(&tb);
            fprintf(stderr, "rndisp %s %.3f ms over %u grid %lux%lux%lu groups %ux%ux%u\n", p->fname.UTF8String, (double)(mach_absolute_time() - dt0) * tb.numer / tb.denom / 1e6, nOver, (unsigned long)grid[0], (unsigned long)grid[1], (unsigned long)grid[2], groups[0], groups[1], groups[2]); }
        if (temps.count) [rn_batch_keep() addObjectsFromArray:temps];   // the dispatch is only recorded: its setBytes buffers stay alive until the batch has run
        if (pdir[0]) {
            rn_vk_batch_sync(vk);
            char fn[320];
            for (unsigned i = 0; i < RN_MTL_SLOTS; i++) if (d->bufs[i]) { snprintf(fn, sizeof(fn), "%s/post_%u.bin", pdir, i); rn_probe_write_buf(vk, d->bufs[i], fn); }
            rn_log("probe dump %s (rc %d)", pdir, rc);
        }
        if (rc == 4) {
            for (unsigned i = 0; i < p->nbind; i++) {
                const unsigned m = p->metalIndex[i];
                if (m >= RN_MTL_SLOTS) continue;
                rn_log("kernel %s binding %u: kind %u metal index %u buffer %p length %lu offset %lu bytes %lu; vk buffer %p length %zu offset %llu", p->fname.UTF8String, i, p->kind[i] & 0xff, m, d->bufs[m], d->bufs[m] ? (unsigned long)d->bufs[m].length : 0ul, (unsigned long)d->offs[m], (unsigned long)d->bytesAt[m].length, av[i].buffer, av[i].buffer ? rn_vk_buffer_length(av[i].buffer) : 0, (unsigned long long)av[i].offset);
            }
            [self fail:@"a buffer offset is not a multiple of the storage buffer offset alignment, or beyond the buffer"];
        }
        else if (rc == 6) [self fail:@"a resource of the pipeline is missing or cannot be used as bound (a texture whose format cannot be a storage image?)"];
        else if (rc) [self fail:[NSString stringWithFormat:@"dispatch failed (%d)", rc]];
    }
    if (vk && scanSrc && st != MTLCommandBufferStatusError && scanId) {       // skip scanout lease/copy for compositor intermediate surfaces never presented by performTransaction
        RNScanSet *preSet = rn_scan_set(vk, scanId, scanW, scanH);
        if (preSet && !rn_surf_should_present(vk, scanId, preSet->head)) scanSrc = NULL;
    }
    if (vk && scanSrc && st != MTLCommandBufferStatusError && scanId) {       // staged frame: the copy into a leased display surface rides in the same submit
        uint32_t sl = 0, hd = 0; rn_vk_image *stage = rn_stage_lease(vk, scanId, scanW, scanH, &sl, &hd);
        if (stage && rn_vk_batch_copy(vk, scanSrc, stage) == 0) { scanStaged = YES; scanSlot = sl; scanHead = hd; scanCopied = YES; }
    }
    RNDeferBatch deferBatch = {0};
    if (vk && scanSrc && st != MTLCommandBufferStatusError && !scanStaged) {       // non-staged scanout (e.g. Pipe 1): fold previous frame's copy into the open batch (1 submit instead of 2)
        if (rn_defer_on()) rn_defer_batch_prepare(vk, scanSrc, scanId, scanW, scanH, &deferBatch);
        else {
            rn_vk_image *scan = rn_scanout_image(vk, scanId, scanW, scanH);
            if (scan && rn_vk_batch_copy(vk, scanSrc, scan) == 0) scanCopied = YES;
        }
    }
    if (vk) rn_shadow_store(vk, shadowDirty);
    if (vk) { const int br = rn_vk_batch_end(vk); if (br) { [self fail:[NSString stringWithFormat:@"render passes failed (%d)", br]]; rn_log_failed_records(records); } }
    if (!vk || !rn_vk_gpu_span(vk, &gpuStart, &gpuEnd)) { gpuStart = hostStart; gpuEnd = rn_media_time(); }
    else if (rn_diag) {   // the card's share of the span: what is left is the host recording and waiting between the submits of one command buffer
        extern int rn_vk_span_n; extern double rn_vk_span_busy; static unsigned said;
        const double sp = gpuEnd - gpuStart;
        if (sp > 0.002 && said++ < 4000) rn_log("gpu span %.2f ms, card %.2f ms, %d submits, %lu records", sp * 1e3, rn_vk_span_busy * 1e3, rn_vk_span_n, (unsigned long)records.count);
    }
    { static double sc = -1; if (sc < 0) { const char *e = getenv("RN_DIAG_SPAN_SCALE"); sc = e ? atof(e) : 0; } if (sc > 0) gpuEnd = gpuStart + (gpuEnd - gpuStart) * sc; }   // diagnostic only: which scores follow the reported span
    {   // RN_SPAN_EACH: per command buffer, the host time since the previous one ended, the body's host time, the GPU span reported and the card time inside it
        static int each = -1; static double prevEnd; if (each < 0) each = getenv("RN_SPAN_EACH") != NULL;
        if (each) { extern int rn_vk_span_n; extern double rn_vk_span_busy; const double now = rn_media_time();
            fprintf(stderr, "rnspan queue %.3f idle %.3f body %.3f span %.3f card %.3f n %d rec %lu\n", commitT ? (hostStart - commitT) * 1e3 : 0.0, prevEnd ? (hostStart - prevEnd) * 1e3 : 0.0, (now - hostStart) * 1e3, (gpuEnd - gpuStart) * 1e3, rn_vk_span_busy * 1e3, rn_vk_span_n, (unsigned long)records.count);
            prevEnd = now; }
    }
    bodyEndT = rn_media_time();
    const double ts0 = rn_media_time(); unsigned long tsb = 0, tssh = 0;
    if (st != MTLCommandBufferStatusError) for (RedNaviMTLBuffer *x in toSync) { tsb += x->len; tssh += x->shbuf_ != NULL; [x rn_synchronized]; }
    const double ts1 = rn_media_time();
    if (srcId) rn_log("srclib: command buffer %llu done", srcId);
    {   // RN_PROBE_KERNELS=a,b: after the command buffer, what the buffers of those kernels hold (small ones in hex, others as nonzero words of the first 64 KB)
        static const char *pk; static dispatch_once_t pko; dispatch_once(&pko, ^{ pk = getenv("RN_PROBE_KERNELS"); });
        static atomic_uint probes;
        if (pk && st != MTLCommandBufferStatusError && atomic_load(&probes) < 4000)
            for (id rec in records) if ([rec isKindOfClass:[RNDispatch class]]) {
                RNDispatch *d = rec; NSString *nm = d->pso ? d->pso->fname : nil;
                if (!nm || !strstr(pk, nm.UTF8String)) continue;
                atomic_fetch_add(&probes, 1);
                NSMutableString *m = [NSMutableString string];
                for (unsigned i = 0; i < RN_MTL_SLOTS; i++) {
                    RedNaviMTLBuffer *x = d->bufs[i]; if (!x) continue;
                    const uint8_t *c = (const uint8_t *)[x contents]; if (!c) continue;
                    c += d->offs[i]; size_t n = x->len > d->offs[i] ? x->len - d->offs[i] : 0;
                    [m appendFormat:@" {%p+%lu}", (__bridge void *)x, (unsigned long)d->offs[i]];
                    if (n <= 64) { [m appendFormat:@" [%u]", i]; for (size_t j = 0; j + 4 <= n; j += 4) [m appendFormat:@" %08x", *(const uint32_t *)(c + j)]; }
                    else { size_t lim = n < 65536 ? n : 65536, nz = 0; for (size_t j = 0; j + 4 <= lim; j += 4) nz += *(const uint32_t *)(c + j) != 0;
                           [m appendFormat:@" [%u] %zu: %zu/%zu nz, %08x %08x %08x %08x", i, n, nz, lim / 4, ((const uint32_t *)c)[0], ((const uint32_t *)c)[1], ((const uint32_t *)c)[2], ((const uint32_t *)c)[3]]; }
                }
                rn_log("probe %s grid %lux%lux%lu:%s", nm.UTF8String, (unsigned long)d->threads.width, (unsigned long)d->threads.height, (unsigned long)d->threads.depth, m.UTF8String);
            }
    }
    const double tl0 = rn_media_time();
    [rn_batch_keep() removeAllObjects];
    if (st != MTLCommandBufferStatusError) { rn_seed_bump_early(shadowEarly, shadowDirty); rn_seed_bump(surfWritten, shadowDirty); for (RedNaviMTLTexture *t in surfWritten) if (!rn_cardcopy(t)) [t syncToSurface]; }
    {   struct stat tst2;
        if (rn_diag && stat("/Users/Shared/rednavi-trace", &tst2) == 0)
            for (id rec in records) if ([rec isKindOfClass:[RNRenderPass class]]) { RNRenderPass *rp = rec; if (rp->nt && rp->tex[0]) rn_trace_dump(rp->tex[0], (unsigned)rp->draws.count); }
    }
    const double tl1 = rn_media_time();
    { const uint64_t ph4 = mach_absolute_time(); if (st != MTLCommandBufferStatusError) [RedNaviMTLBuffer syncNoCopy:noCopyUsed in:NO]; rn_ph(4, ph4); }
    const double tl2 = rn_media_time();
    if (scanSrc && st != MTLCommandBufferStatusError) {
        RNScanSet *finSet = rn_scan_set(rn_vk_shared(), scanId, scanW, scanH);
        const unsigned finHead = (finSet && finSet->head < 2) ? finSet->head : 0;
        if (scanStaged) { uint32_t sl = scanSlot, hd = scanHead; if (rn_stage_commit(hd, scanId, sl) == 0) { rn_frame_done(); rn_frame_note(scanSrc); @synchronized ([RedNaviMTLTexture class]) { rn_last_shown_set(finHead, scanSrc, scanW, scanH); } rn_scan_dump(scanSrc, scanW, scanH); } }
        else if (deferBatch.active) { @synchronized ([RedNaviMTLTexture class]) { rn_last_shown_set(finHead, scanSrc, scanW, scanH); } rn_frame_done(); if (deferBatch.copiedOld) { rn_frame_note(deferBatch.old); rn_scan_dump(deferBatch.old, deferBatch.ow, deferBatch.oh); } rn_defer_wait(rn_defer_queue(), deferBatch.head, deferBatch.gen, deferBatch.waitMs); }
        else if (rn_defer_on()) { @synchronized ([RedNaviMTLTexture class]) { rn_last_shown_set(finHead, scanSrc, scanW, scanH); } rn_frame_done(); rn_defer_frame(scanSrc, scanId, scanW, scanH); }
        else {      // the frame reaches the scanout before the buffer is reported complete: a completion handler lets the client reuse the surface
            rn_vk_image *scan = scanCopied ? NULL : rn_scanout_image(rn_vk_shared(), scanId, scanW, scanH);
            if (scanCopied || (scan && rn_vk_image_copy(rn_vk_shared(), scanSrc, scan) == 0)) { @synchronized ([RedNaviMTLTexture class]) { rn_last_shown_set(finHead, scanSrc, scanW, scanH); } rn_frame_done(); rn_frame_note(scanSrc); rn_scan_dump(scanSrc, scanW, scanH); }
            else { static unsigned said; if (said++ < 20) rn_log("direct scanout: the finished frame (%lux%lu) could not be copied into the scanout", (unsigned long)scanW, (unsigned long)scanH); }
        }
    }
    if (queuedTex) {        // the card's work is done and the surfaces are written back: host accesses to the textures may go on
        pthread_mutex_lock(&g_texq_mu);
        for (RedNaviMTLTexture *t in queuedTex) { atomic_fetch_sub(&t->queued_, 1); if (useCounted && t->surf) IOSurfaceDecrementUseCount(t->surf); }
        pthread_cond_broadcast(&g_texq_cv);
        pthread_mutex_unlock(&g_texq_mu);
        queuedTex = nil;
    }
    [self publishScheduled];                    // a buffer that wrote an IOSurface: only now
    if (st != MTLCommandBufferStatusError) st = MTLCommandBufferStatusCompleted;
    NSArray *doneHandlers; @synchronized(completed) { handlersRun = YES; doneHandlers = [completed copy]; [completed removeAllObjects]; }
    { const uint64_t ph6 = mach_absolute_time(); for (MTLCommandBufferHandler h in doneHandlers) h((id)self); rn_ph(6, ph6); }
    for (id<MTLDrawable> dr in presents) [dr present];
    { static int each = -1; if (each < 0) each = getenv("RN_SPAN_EACH") != NULL; if (each) fprintf(stderr, "rnsync %lu bufs %lu bytes %lu shbuf %.3f ms\n", (unsigned long)toSync.count, tsb, tssh, (ts1 - ts0) * 1e3); if (each) fprintf(stderr, "rntail %.3f surf %.3f nocopy %.3f n %lu after %.3f\n", (rn_media_time() - hostStart) * 1e3, (tl1 - tl0) * 1e3, (tl2 - tl1) * 1e3, (unsigned long)noCopyUsed.count, (rn_media_time() - tl2) * 1e3); }
    sigT = rn_media_time(); atomic_store_explicit(&signaled_, 1, memory_order_release);
    dispatch_semaphore_signal(done);
}
- (void)waitUntilCompleted {
    if (asyncIntermediate_) return;
    [self rn_waitCompleted];
}
- (void)rn_waitCompleted {
    if (st < MTLCommandBufferStatusCommitted) return;
    static int each = -1; if (each < 0) each = getenv("RN_SPAN_EACH") != NULL;
    const double w0 = each ? rn_media_time() : 0;
    // A short spin before sleeping: Geekbench's image workloads wait on every command buffer right after committing it, and waking a sleeping thread costs tens of microseconds each
    // time. RN_WAIT_SPIN_US sets the spin (0 turns it off).
    static int spinUs = -1; if (spinUs < 0) { const char *e = getenv("RN_WAIT_SPIN_US"); spinUs = e ? atoi(e) : 0; }
    if (spinUs > 0 && !atomic_load_explicit(&signaled_, memory_order_acquire)) {
        const uint64_t end = mach_absolute_time() + (uint64_t)spinUs * 1000;    // nanoseconds: the timebase is 1/1 on Intel
        while (!atomic_load_explicit(&signaled_, memory_order_acquire) && mach_absolute_time() < end) __builtin_ia32_pause();
    }
    dispatch_semaphore_wait(done, DISPATCH_TIME_FOREVER);
    {   // RN_LAT_STATS: per 2000 waited command buffers, the mean queue, body, tail (body end to signal) and wake (signal to the waiter running) times in microseconds
        static int ls = -1; if (ls < 0) ls = getenv("RN_LAT_STATS") != NULL;
        if (ls && sigT > 0) {
            static double sq, sb, st2, sw, sd, sl; static int sn; const double now = rn_media_time();
            sd += runT - commitT; sl += lockedT - runT; sq += hostStart - commitT; sb += bodyEndT - hostStart; st2 += sigT - bodyEndT; sw += now - sigT;
            if (++sn == 2000) { fprintf(stderr, "rnlat dispatch %.1f lock %.1f queue %.1f body %.1f tail %.1f wake %.1f us\n", sd / sn * 1e6, sl / sn * 1e6, sq / sn * 1e6, sb / sn * 1e6, st2 / sn * 1e6, sw / sn * 1e6); sq = sb = st2 = sw = sd = sl = 0; sn = 0; }
        }
    }
    if (each) fprintf(stderr, "rnwait %.3f since-commit %.3f\n", (rn_media_time() - w0) * 1e3, (w0 - commitT) * 1e3);
    dispatch_semaphore_signal(done);
}
@end


// Textures made inside a buffer ("client storage": CoreAnimation puts the pixels of a small image in a pooled MTLBuffer and makes a texture over them; without this it logged
// "nil client storage texture from buffer" thousands of times and the image was never drawn). The texture keeps the buffer and copies the rows out of it before each command buffer.
@implementation RedNaviMTLBuffer (RNTexture)
- (id<MTLTexture>)newTiledTextureWithDescriptor:(MTLTextureDescriptor *)desc offset:(NSUInteger)offset bytesPerRow:(NSUInteger)bytesPerRow { return [self newTextureWithDescriptor:desc offset:offset bytesPerRow:bytesPerRow]; }
- (id<MTLTexture>)newTextureWithDescriptor:(MTLTextureDescriptor *)desc offset:(NSUInteger)offset bytesPerRow:(NSUInteger)bytesPerRow {
    static int said;
    if (said < 12) { said++; rn_log("newTextureWithDescriptor:offset:bytesPerRow: on a buffer of %lu bytes: %lux%lu format %lu type %ld offset %lu bytes per row %lu", (unsigned long)len, (unsigned long)desc.width, (unsigned long)desc.height, (unsigned long)desc.pixelFormat, (long)desc.textureType, (unsigned long)offset, (unsigned long)bytesPerRow); }
    RedNaviMTLTexture *t = [[RedNaviMTLTexture alloc] initWithDevice:dev descriptor:desc];
    if (!t) return nil;
    if (offset + (t->h ? (t->h - 1) * bytesPerRow : 0) + t->w * t->texel > len || bytesPerRow < t->w * t->texel) {
        rn_log("texture over a buffer: %lux%lu with %u bytes per texel, offset %lu, bytes per row %lu does not fit a buffer of %lu bytes", (unsigned long)t->w, (unsigned long)t->h, t->texel, (unsigned long)offset, (unsigned long)bytesPerRow, (unsigned long)len);
        return nil;
    }
    t->srcBuf = self; t->srcOff = offset; t->srcBpr = bytesPerRow;
    // A command buffer that uses the texture copies the rows in on the card first (commitBody), so nothing is read here when the card can do that copy: the read back through a staging
    // buffer was a large part of the CPU time of Geekbench's Photo and RAW workloads. Where it cannot (WindowServer, rows the card cannot address), the rows go through the host copy.
    if (rn_is_ws() || !t->img || rn_vk_image_skip_upload(rn_vk_shared(), t->img, b, offset, bytesPerRow)) [t syncFromBuffer];
    return t;
}
@end


// A texture over memory the caller owns (the SPI CoreAnimation uses for "client storage" images, newTiledTextureWithBytesNoCopy:...): the rows are copied out of the memory before each
// command buffer that uses the texture (the caller may change them between frames) and the caller's deallocator runs when the texture goes.
static RedNaviMTLTexture *rn_texture_over_bytes(id<MTLDevice> dev, MTLTextureDescriptor *desc, void *bytes, NSUInteger len, NSUInteger off, NSUInteger bpr, void (^dealloc)(void *, NSUInteger)) {
    static int said;
    if (said < 12) { said++; rn_log("texture over client memory: %lux%lu format %lu, %lu bytes, offset %lu, bytes per row %lu", (unsigned long)desc.width, (unsigned long)desc.height, (unsigned long)desc.pixelFormat, (unsigned long)len, (unsigned long)off, (unsigned long)bpr); }
    RedNaviMTLTexture *t = [[RedNaviMTLTexture alloc] initWithDevice:dev descriptor:desc];
    if (!t) return nil;
    if (!bytes || bpr < t->w * t->texel || off + (t->h ? (t->h - 1) * bpr : 0) + t->w * t->texel > len) {
        rn_log("texture over client memory: %lux%lu with %u bytes per texel does not fit %lu bytes at offset %lu, bytes per row %lu", (unsigned long)t->w, (unsigned long)t->h, t->texel, (unsigned long)len, (unsigned long)off, (unsigned long)bpr);
        return nil;
    }
    t->srcRaw = (uint8_t *)bytes + off; t->srcBase = bytes; t->srcLen = len; t->srcBpr = bpr;
    if (dealloc) t->srcDealloc = [dealloc copy];
    [t syncFromBuffer];
    return t;
}

@interface RedNaviMTLCommandQueue : NSObject {
    id<MTLDevice> dev;
    NSString *label_;
    NSMutableOrderedSet *resSets_;                   // residency sets added to the queue (macOS 15): kept alive with it, nothing to make resident
}
- (instancetype)initWithDevice:(id<MTLDevice>)d;
@end
@implementation RedNaviMTLCommandQueue
+ (void)load { class_addProtocol(self, @protocol(MTLCommandQueue)); }
- (instancetype)initWithDevice:(id<MTLDevice>)d { if ((self = [super init])) dev = d; return self; }
- (id<MTLDevice>)device { return dev; }
- (NSString *)label { return label_; }
- (void)setLabel:(NSString *)l { label_ = [l copy]; }
- (id<MTLCommandBuffer>)commandBuffer { return (id)[[RedNaviMTLCommandBuffer alloc] initWithQueue:(id)self device:dev]; }
- (id<MTLCommandBuffer>)commandBufferWithUnretainedReferences { return [self commandBuffer]; }
- (void)addResidencySet:(id)set { if (!set) return; @synchronized (self) { if (!resSets_) resSets_ = [NSMutableOrderedSet new]; [resSets_ addObject:set]; } }
- (void)addResidencySets:(const id __unsafe_unretained [])sets count:(NSUInteger)n { for (NSUInteger i = 0; i < n; i++) [self addResidencySet:sets[i]]; }
- (void)removeResidencySet:(id)set { if (set) @synchronized (self) { [resSets_ removeObject:set]; } }
- (void)removeResidencySets:(const id __unsafe_unretained [])sets count:(NSUInteger)n { for (NSUInteger i = 0; i < n; i++) [self removeResidencySet:sets[i]]; }
- (id<MTLCommandBuffer>)commandBufferWithDescriptor:(MTLCommandBufferDescriptor *)descriptor { return [self commandBuffer]; }
- (void)insertDebugCaptureBoundary {}
@end


// ---------------------------------------------------------------------------------------------------------------------------------------- libraries and functions


// Function constants (docs/M6_WINDOWSERVER_STUDY.md: QuartzCore builds its shaders from one source with them). MTLFunctionConstantValues has no public way to read back what was set;
// its internal class has newIndexedConstantArray and newNamedConstantArray (MTLIndexedConstantValue: index, dataType, data; MTLNamedConstantValue: the same with name). They are private,
// so they are used only if the object answers them, and a macOS without them makes function specialization fail with a message instead of ignoring the values.
static unsigned rn_data_type_size(MTLDataType t) {
    switch (t) {
    case MTLDataTypeBool: case MTLDataTypeChar: case MTLDataTypeUChar: return 1;
    case MTLDataTypeBool2: case MTLDataTypeChar2: case MTLDataTypeUChar2: case MTLDataTypeShort: case MTLDataTypeUShort: case MTLDataTypeHalf: return 2;
    case MTLDataTypeBool3: case MTLDataTypeChar3: case MTLDataTypeUChar3: return 3;
    case MTLDataTypeBool4: case MTLDataTypeChar4: case MTLDataTypeUChar4: case MTLDataTypeShort2: case MTLDataTypeUShort2: case MTLDataTypeHalf2: case MTLDataTypeInt: case MTLDataTypeUInt: case MTLDataTypeFloat: return 4;
    case MTLDataTypeShort3: case MTLDataTypeUShort3: case MTLDataTypeHalf3: return 6;
    case MTLDataTypeShort4: case MTLDataTypeUShort4: case MTLDataTypeHalf4: case MTLDataTypeInt2: case MTLDataTypeUInt2: case MTLDataTypeFloat2: return 8;
    case MTLDataTypeInt3: case MTLDataTypeUInt3: case MTLDataTypeFloat3: return 12;
    case MTLDataTypeInt4: case MTLDataTypeUInt4: case MTLDataTypeFloat4: return 16;
    // long and ulong (81 to 84 and 85 to 88; numbers, as the SDK names are newer than the deployment target): MetalPerformanceShaders specializes its kernels with them (Geekbench, 2026-11-22)
    case 81: case 85: return 8;
    case 82: case 86: return 16;
    case 83: case 87: return 24;
    case 84: case 88: return 32;
    default: return 0;
    }
}
static NSArray<NSDictionary *> *rn_capture_constants(MTLFunctionConstantValues *values, NSString **why) {
    if (!values) return nil;
    SEL si = sel_registerName("newIndexedConstantArray"), sn = sel_registerName("newNamedConstantArray");
    if (![values respondsToSelector:si] || ![values respondsToSelector:sn]) { *why = @"cannot read the function constant values on this macOS (private accessors missing)"; return nil; }
    NSMutableArray *out = [NSMutableArray array];
    NSArray *idx = ((id (*)(id, SEL))objc_msgSend)(values, si), *named = ((id (*)(id, SEL))objc_msgSend)(values, sn);
    for (int k = 0; k < 2; k++) for (id v in (k ? named : idx)) {
        if (![v respondsToSelector:@selector(dataType)] || ![v respondsToSelector:@selector(data)]) { *why = @"unexpected function constant value object"; return nil; }
        const MTLDataType t = ((MTLDataType (*)(id, SEL))objc_msgSend)(v, @selector(dataType));
        const unsigned n = rn_data_type_size(t);
        const void *p = ((const void *(*)(id, SEL))objc_msgSend)(v, @selector(data));
        if (!n || !p) { *why = [NSString stringWithFormat:@"function constant with data type %lu is not supported", (unsigned long)t]; return nil; }
        NSData *d = [NSData dataWithBytes:p length:n];
        if (k) [out addObject:@{@"name": ((NSString *(*)(id, SEL))objc_msgSend)(v, @selector(name)), @"data": d}];
        else [out addObject:@{@"index": @(((NSUInteger (*)(id, SEL))objc_msgSend)(v, @selector(index))), @"data": d}];
    }
    return out;
}
// The C array rn_air_translate_stage_fc takes, for a function's constants (the strings stay owned by `fcs`).
// There is no upper limit: VideoToolbox's transfer kernels have 243 constants, and the ones past a limit of 64 were the colour matrix (HEIC pictures and video stills came out black).
// `out` must hold rn_fc_room(fcs) entries.
static NSUInteger rn_fc_room(NSArray<NSDictionary *> *fcs) { return MAX(fcs.count, 1); }
static unsigned rn_fc_array(NSArray<NSDictionary *> *fcs, rn_air_const *out) {
    unsigned n = 0;
    for (NSDictionary *d in fcs) {
        NSData *data = d[@"data"];
        out[n++] = (rn_air_const){d[@"index"] ? (int32_t)[d[@"index"] intValue] : -1, d[@"name"] ? [d[@"name"] UTF8String] : NULL, (uint32_t)data.length, data.bytes};
    }
    return n;
}

@interface RedNaviMTLFunction : NSObject {
@public
    NSString *name;
    MTLFunctionType type;
    NSData *bitcode;
    id<MTLDevice> dev;
    NSString *label_;
    NSArray<NSDictionary *> *fcs;                    // function constants: @"index" (NSNumber) or @"name", and @"data" (NSData)
    NSArray<NSDictionary *> *args;                   // OpenGL functions: the buffers, textures and samplers of the AIR metadata (rn_gl_args), for the pipeline reflection
    NSString *sname;                                 // the specialized name (MTLFunctionDescriptor.specializedName), which -name answers; `name` stays the symbol in the bitcode
    id lib;                                          // the RedNaviMTLLibrary it came from (its visible functions are what its bitcode can refer to statically)
    NSArray *deps;                                   // stitched and DAG functions: the visible functions of the callees' libraries that they call (rn_static_deps)
    NSArray *linkedFns;                              // a kernel linked for a pipeline (rn_linked_kernel): the functions of the pipeline in order; the one at k has the handle word k + 1 (rn_mtl3_functable.inc)
    uint8_t bcHash[32]; BOOL bcHashed;               // -bitCodeHash: SHA-256 of the bitcode, made on first use
}
@end
static void rn_probe_write_buf(rn_vk *vk, RedNaviMTLBuffer *x, const char *fn) {
    const void *c = x->managedDev_ ? NULL : [x contents]; rn_vk_buffer *t = NULL;     // a Managed buffer in VRAM: its CPU copy is not what the card holds
    if (x->managedDev_) [RedNaviMTLBuffer rn_flushDirty:x];
    if (!c) {       // a buffer in VRAM the CPU cannot map: copied on the card into a host buffer first
        if (!x->b || !(t = rn_vk_buffer_create(vk, x->len))) return;
        if (rn_vk_buffer_copy(vk, x->b, 0, t, 0, x->len)) { rn_vk_buffer_destroy(vk, t); return; }
        c = rn_vk_buffer_contents(t);
    }
    FILE *f = fopen(fn, "wb");
    if (f) { fwrite(c, 1, x->len, f); fclose(f); }
    if (t) rn_vk_buffer_destroy(vk, t);
}
static void rn_probe_write_fcs(FILE *mf, id fn) {
    if (![fn isKindOfClass:[RedNaviMTLFunction class]]) return;
    for (NSDictionary *fc in ((RedNaviMTLFunction *)fn)->fcs) {
        const uint8_t *fb = [fc[@"data"] bytes]; const NSUInteger fl = [fc[@"data"] length];
        fprintf(mf, "fc %s ", fc[@"index"] ? [[fc[@"index"] description] UTF8String] : [fc[@"name"] UTF8String]);
        for (NSUInteger j = 0; j < fl; j++) fprintf(mf, "%02x", fb[j]);
        fprintf(mf, "\n");
    }
}
@implementation RedNaviMTLFunction
+ (void)load { class_addProtocol(self, @protocol(MTLFunction)); }
- (id<MTLDevice>)device { return dev; }
- (NSString *)name { return sname ?: name; }
// CoreImage keys its kernel cache on this 32-byte hash (CIKernel kernelWithFunctionName:fromMetalLibraryData:, used by PencilKit in Notes) and reads it without a NULL check: answered
// zero, Notes crashed on launch (2026-12-06). Metal's own function answers the bitcode's SHA-256; any stable hash of the bitcode serves as a cache key.
- (const void *)bitCodeHash {
    @synchronized (self) { if (!bcHashed) { CC_SHA256(bitcode.bytes, (CC_LONG)bitcode.length, bcHash); bcHashed = YES; } }
    return bcHash;
}
- (NSString *)label { return label_; }
- (void)setLabel:(NSString *)l { label_ = [l copy]; }
- (MTLFunctionType)functionType { return type; }
- (MTLPatchType)patchType { return MTLPatchTypeNone; }
- (NSInteger)patchControlPointCount { return -1; }
- (NSArray *)vertexAttributes { return nil; }
- (NSArray *)stageInputAttributes { return nil; }
- (NSDictionary<NSString *, MTLFunctionConstant *> *)functionConstantsDictionary { return @{}; }
- (MTLFunctionOptions)options { return MTLFunctionOptionNone; }
@end

@interface RedNaviMTLLibrary : NSObject {
@public
    id<MTLDevice> dev;
    NSData *data;
    NSMutableDictionary<NSString *, RedNaviMTLFunction *> *funcs;
    NSArray<NSString *> *names;
    NSString *label_;
}
- (instancetype)initWithDevice:(id<MTLDevice>)d data:(NSData *)blob error:(NSError **)error;
@end
@implementation RedNaviMTLLibrary
+ (void)load { class_addProtocol(self, @protocol(MTLLibrary)); }
- (instancetype)initWithDevice:(id<MTLDevice>)d data:(NSData *)blob error:(NSError **)error {
    if (error) *error = nil;                         // callers (CoreDisplay) leave it uninitialised and read it after a success
    if (!(self = [super init])) return nil;
    // MPSImage's library has 1837 functions (MPS asks for them by name and asserts when one is missing): the list lives on the heap and is big enough for any system library
    enum { RN_MAX_LIB_FUNCS = 8192 };
    NSMutableData *fnStore = [NSMutableData dataWithLength:sizeof(rn_mtl_func) * RN_MAX_LIB_FUNCS];
    rn_mtl_func *fn = (rn_mtl_func *)fnStore.mutableBytes;
    unsigned cnt = 0;
    // A fat file (QuartzCore's default.metallib: one slice of AIR and the rest GPU binaries for other targets) holds the AIR in the slice that parses
    if (blob.length > 8 && memcmp(blob.bytes, "\xca\xfe\xba\xbe", 4) == 0) {
        const uint8_t *b = blob.bytes;
        const unsigned nslices = (b[4] << 24) | (b[5] << 16) | (b[6] << 8) | b[7];
        for (unsigned i = 0; i < nslices && i < 32 && 8 + 20 * (i + 1) <= blob.length; i++) {
            const uint8_t *e = b + 8 + 20 * i;
            const unsigned long off = ((unsigned long)e[8] << 24) | (e[9] << 16) | (e[10] << 8) | e[11], sz = ((unsigned long)e[12] << 24) | (e[13] << 16) | (e[14] << 8) | e[15];
            if (off + sz > blob.length || sz < 8) continue;
            NSData *slice = [blob subdataWithRange:NSMakeRange(off, sz)];
            unsigned c2 = 0;
            if (rn_metallib_parse(slice.bytes, slice.length, fn, RN_MAX_LIB_FUNCS, &c2) == 0) { blob = slice; rn_log("library: fat file, using slice %u (%lu bytes)", i, sz); break; }
        }
    }
    int rc = rn_metallib_parse(blob.bytes, blob.length, fn, RN_MAX_LIB_FUNCS, &cnt);
    if (rc) {
        rn_log("newLibraryWithData: not a metallib this reader understands (code %d)", rc);
        if (error) *error = [NSError errorWithDomain:MTLLibraryErrorDomain code:MTLLibraryErrorUnsupported userInfo:@{NSLocalizedDescriptionKey: [NSString stringWithFormat:@"unreadable metallib (%d)", rc]}];
        return nil;
    }
    dev = d; data = blob; funcs = [NSMutableDictionary new];
    NSMutableArray *nm = [NSMutableArray new];
    if (cnt > RN_MAX_LIB_FUNCS) { rn_log("library: %u functions, only the first %d are kept", cnt, RN_MAX_LIB_FUNCS); cnt = RN_MAX_LIB_FUNCS; }
    for (unsigned i = 0; i < cnt; i++) {
        RedNaviMTLFunction *f = [RedNaviMTLFunction new];
        f->name = @(fn[i].name);
        f->type = (MTLFunctionType)(fn[i].type + 1);       // the container has 0 vertex, 1 fragment, 2 kernel
        f->bitcode = [blob subdataWithRange:NSMakeRange(fn[i].bitcode_off, fn[i].bitcode_size)];
        f->dev = d;
        funcs[f->name] = f;
        [nm addObject:f->name];
    }
    names = nm;
    rn_log("library: %u functions", cnt);
    return self;
}
- (id<MTLDevice>)device { return dev; }
- (NSString *)label { return label_; }
- (void)setLabel:(NSString *)l { label_ = [l copy]; }
- (NSArray<NSString *> *)functionNames { return names; }
- (MTLLibraryType)type { return MTLLibraryTypeExecutable; }
- (NSString *)installName { return nil; }
- (id<MTLFunction>)newFunctionWithName:(NSString *)functionName {
    RedNaviMTLFunction *f = funcs[functionName];
    rn_log("function requested: %s%s", functionName.UTF8String, f ? "" : " (not in the library)");
    if (!f) return nil;
    RedNaviMTLFunction *c = [RedNaviMTLFunction new];
    c->name = f->name; c->type = f->type; c->bitcode = f->bitcode; c->dev = f->dev; c->lib = self; c->deps = f->deps;   // a stitched or DAG function keeps the visible functions it calls (MPS softmax: constantScalar_f calls MPSCore's emptyValueCoordSize_f)
    return (id)c;
}
- (id<MTLFunction>)newFunctionWithName:(NSString *)functionName constantValues:(MTLFunctionConstantValues *)constantValues error:(NSError **)error {
    if (error) *error = nil;                         // CoreDisplay leaves it uninitialised and tests it after a success: a stale value crashed WindowServer
    RedNaviMTLFunction *c = (RedNaviMTLFunction *)[self newFunctionWithName:functionName];
    if (!c) { if (error) *error = [NSError errorWithDomain:MTLLibraryErrorDomain code:MTLLibraryErrorFunctionNotFound userInfo:@{NSLocalizedDescriptionKey: [NSString stringWithFormat:@"Function %@ was not found in the library", functionName]}]; return nil; }
    NSString *why = nil;
    c->fcs = rn_capture_constants(constantValues, &why);
    if (getenv("RN_LOG_CONSTANTS")) for (NSDictionary *d in c->fcs) {
        const uint8_t *p = [d[@"data"] bytes]; NSUInteger n = [d[@"data"] length]; char hex[40] = ""; for (NSUInteger i = 0; i < n && i < 16; i++) snprintf(hex + 2 * i, 3, "%02x", p[i]);
        rn_log("  constant %s = %s", d[@"index"] ? [[d[@"index"] description] UTF8String] : [d[@"name"] UTF8String], hex);
    }
    if (why) {
        rn_log("function constants of %s: %s", functionName.UTF8String, why.UTF8String);
        if (error) *error = [NSError errorWithDomain:MTLLibraryErrorDomain code:MTLLibraryErrorCompileFailure userInfo:@{NSLocalizedDescriptionKey: why}];
        return nil;
    }
    return (id)c;
}
- (id<MTLFunction>)newFunctionWithDescriptor:(MTLFunctionDescriptor *)descriptor error:(NSError **)error {
    if (error) *error = nil;
    if (descriptor.binaryArchives.count || descriptor.options) rn_log("newFunctionWithDescriptor: binary archives and options are ignored");
    RedNaviMTLFunction *f = (RedNaviMTLFunction *)[self newFunctionWithName:descriptor.name constantValues:descriptor.constantValues error:error];
    // MetalPerformanceShaders names its specializations (read_0_268435488__f for read_f with two constants) and refers to them by that name in a DAG (newLibraryWithDAG:)
    if (f && descriptor.specializedName.length) f->sname = [descriptor.specializedName copy];
    return (id)f;
}
- (void)newFunctionWithDescriptor:(MTLFunctionDescriptor *)descriptor completionHandler:(void (^)(id<MTLFunction>, NSError *))completionHandler {
    NSError *e = nil;
    id<MTLFunction> f = [self newFunctionWithDescriptor:descriptor error:&e];
    completionHandler(f, e);
}
- (void)newFunctionWithName:(NSString *)functionName constantValues:(MTLFunctionConstantValues *)constantValues completionHandler:(void (^)(id<MTLFunction>, NSError *))completionHandler {
    NSError *e = nil;
    id<MTLFunction> f = [self newFunctionWithName:functionName constantValues:constantValues error:&e];
    completionHandler(f, e);
}
@end

// ------------------------------------------------------------------------------------------------------------------------------------ stitched libraries
// CoreImage compiles a whole filter graph into one kernel with newLibraryWithStitchedDescriptor: (SPI classes: MTLFunctionStitching*; the shapes are in docs/M6_WINDOWSERVER_STUDY.md, found
// with tools/ci_stitch_dump.m on a Mac with a real GPU). The translator turns the graph and the stitchable functions' bitcode into the LLVM text of a kernel (rn_air_stitch); the
// library answered here holds one RedNaviMTLFunction per graph, whose "bitcode" is that text, which rn_air_translate_stage_fc takes in place of bitcode.
static BOOL rn_class_is(id o, const char *name) { return o && strcmp(class_getName(object_getClass(o)), name) == 0; }
static BOOL rn_is_early_return(id n) {
    if (strstr(class_getName(object_getClass(n)), "EarlyReturn")) return YES;
    return [n respondsToSelector:@selector(isEarlyReturn)] && [[n valueForKey:@"isEarlyReturn"] boolValue];
}
// The index of node n in list, adding it (and what it refers to) when it is not there: graphs list their nodes, but an argument may be one that was not.
static NSUInteger rn_stitch_index(NSMutableArray *list, id n) {
    NSUInteger at = [list indexOfObjectIdenticalTo:n];
    if (at != NSNotFound) return at;
    at = list.count;
    [list addObject:n];
    if ([n respondsToSelector:@selector(arguments)]) for (id a in [n valueForKey:@"arguments"]) if ([a isKindOfClass:[MTLFunctionStitchingFunctionNode class]]) rn_stitch_index(list, a);
    if ([n respondsToSelector:@selector(controlDependencies)]) for (id d in [n valueForKey:@"controlDependencies"]) rn_stitch_index(list, d);
    if (rn_is_early_return(n)) { id c = [n valueForKey:@"condition"]; if (c) rn_stitch_index(list, c); }
    return at;
}

// The visible functions that the functions fns call by name (a call through @X.MTL_VISIBLE_FN_REF to a function X of their own library, which Metal resolves when it links: MPS's
// reductionStitched functions call emptyValueCoordSize_f of MPSCore's library), and the ones those call, without the ones in fns. The bitcode keeps the name as text.
// withGiven: a function of fns that another one calls this way is listed too. A stitched function needs that: it links only the functions its nodes call, and MPS passes
// emptyValueCoordSize_f among a reduction's stitched functions although no node calls it (softmax gave NaN: constantScalar_f's call to it became a stub, 2026-11-25).
static NSArray *rn_static_deps(NSArray *fns, BOOL withGiven) {
    NSMutableArray *out = [NSMutableArray array];
    NSMutableSet *have = [NSMutableSet set];
    NSMutableArray *todo = [NSMutableArray array];
    for (RedNaviMTLFunction *f in fns) if ([f isKindOfClass:[RedNaviMTLFunction class]]) { if (!withGiven) { [have addObject:f.name]; [have addObject:f->name]; } [todo addObject:f]; }
    for (NSUInteger i = 0; i < todo.count; i++) {
        RedNaviMTLFunction *f = todo[i];
        if (getenv("RN_LOG_LINKED")) rn_log("static deps: %s (%s) lib %p names %lu deps %lu ref %d", f->name.UTF8String, f.name.UTF8String, f->lib, (unsigned long)((RedNaviMTLLibrary *)f->lib)->names.count, (unsigned long)f->deps.count, memmem(f->bitcode.bytes, f->bitcode.length, ".MTL_VISIBLE_FN_REF", 19) != NULL);
        for (RedNaviMTLFunction *d in f->deps) if (![have containsObject:d->name]) { [have addObject:d->name]; [out addObject:d]; [todo addObject:d]; }
        RedNaviMTLLibrary *l = f->lib;
        if (!l || !memmem(f->bitcode.bytes, f->bitcode.length, ".MTL_VISIBLE_FN_REF", 19)) continue;
        for (NSString *n in l->names) {
            if ([have containsObject:n]) continue;
            NSData *ref = [[n stringByAppendingString:@".MTL_VISIBLE_FN_REF"] dataUsingEncoding:NSUTF8StringEncoding];
            if (!memmem(f->bitcode.bytes, f->bitcode.length, ref.bytes, ref.length)) continue;
            RedNaviMTLFunction *d = (RedNaviMTLFunction *)[l newFunctionWithName:n];
            if (!d) continue;
            [have addObject:n]; [out addObject:d]; [todo addObject:d];
        }
    }
    return out;
}

static NSString *rn_stitch_graph(id<MTLDevice> dev, id graph, NSArray *fnObjs, RedNaviMTLFunction *__autoreleasing *out) {
    NSString *kernel = [graph valueForKey:@"functionName"];
    if (!kernel.length) return @"a graph without a function name";
    for (id a in [graph valueForKey:@"attributes"]) {
        const char *cn = class_getName(object_getClass(a));
        if (!strstr(cn, "AttributeKernel") && !strstr(cn, "AlwaysInline")) return [NSString stringWithFormat:@"graph attribute %s", cn];
    }
    NSMutableArray *list = [NSMutableArray arrayWithArray:[graph valueForKey:@"nodes"]];
    // MetalPerformanceShaders (MPSKernelUserDAG) stitches visible functions too: a graph whose nodes take the function's arguments (MTLFunctionStitchingInputNode) and whose outputNode
    // is the value it returns. It becomes a visible function (rn_air_stitch_function), which MPS links into a kernel as the DAG functions are (rn_linked_kernel).
    id outNode = [graph respondsToSelector:@selector(outputNode)] ? [graph valueForKey:@"outputNode"] : nil;
    if (outNode && [list indexOfObjectIdenticalTo:outNode] == NSNotFound) [list addObject:outNode];
    for (NSUInteger i = 0; i < list.count; i++) rn_stitch_index(list, list[i]);       // appends what the listed nodes refer to
    const NSUInteger nn = list.count;
    BOOL isFunction = NO;
    NSMutableData *argStore = [NSMutableData data], *depStore = [NSMutableData data];
    NSMutableData *nodeStore = [NSMutableData dataWithLength:sizeof(rn_air_stitch_node) * MAX(nn, 1)];
    rn_air_stitch_node *nodes = nodeStore.mutableBytes;
    // two passes: the storage grows while the arguments are written, so the pointers are fixed up after
    NSMutableArray<NSNumber *> *argOff = [NSMutableArray array], *depOff = [NSMutableArray array];
    for (NSUInteger i = 0; i < nn; i++) {
        id n = list[i];
        rn_air_stitch_node *rn = &nodes[i];
        [argOff addObject:@(argStore.length / sizeof(rn_air_stitch_arg))];
        [depOff addObject:@(depStore.length / sizeof(uint32_t))];
        if (rn_is_early_return(n)) {
            id c = [n valueForKey:@"condition"];
            if (!c || ![c isKindOfClass:[MTLFunctionStitchingFunctionNode class]]) return @"an early return whose condition is not a function node";
            rn->name = NULL; rn->condition = (uint32_t)rn_stitch_index(list, c);
        } else if ([n isKindOfClass:[MTLFunctionStitchingFunctionNode class]]) {
            rn->name = [[n valueForKey:@"name"] UTF8String];
            for (id a in [n valueForKey:@"arguments"]) {
                rn_air_stitch_arg x = {0, 0, 0, 0};
                const char *cn = class_getName(object_getClass(a));
                if ([a isKindOfClass:[MTLFunctionStitchingFunctionNode class]]) { x.kind = 0; x.a = (uint32_t)rn_stitch_index(list, a); }
                else if (!strcmp(cn, "MTLFunctionStitchingInputBufferAddress")) { x.kind = 1; x.a = [[a valueForKey:@"bindIndex"] unsignedIntValue]; x.b = [[a valueForKey:@"byteOffset"] unsignedLongLongValue]; x.c = [[a valueForKey:@"dereference"] boolValue]; }
                else if (!strcmp(cn, "MTLFunctionStitchingInputBuffer")) { x.kind = 2; x.a = [[a valueForKey:@"bindIndex"] unsignedIntValue]; }
                else if (!strcmp(cn, "MTLFunctionStitchingInputTexture")) { x.kind = 3; x.a = [[a valueForKey:@"bindIndex"] unsignedIntValue]; }
                else if (!strcmp(cn, "MTLFunctionStitchingInputSampler")) { x.kind = 4; x.a = [[a valueForKey:@"bindIndex"] unsignedIntValue]; }
                else if (!strcmp(cn, "MTLFunctionStitchingBuiltinThreadPositionInGrid")) x.kind = 5;
                else if (!strcmp(cn, "MTLFunctionStitchingBuiltinThreadPositionInThreadgroup")) x.kind = 6;
                else if ([a isKindOfClass:[MTLFunctionStitchingInputNode class]]) { x.kind = 9; x.a = (uint32_t)((MTLFunctionStitchingInputNode *)a).argumentIndex; isFunction = YES; }
                else return [NSString stringWithFormat:@"a node argument of class %s", cn];
                [argStore appendBytes:&x length:sizeof(x)];
                rn->nargs++;
            }
            for (id d in [n valueForKey:@"controlDependencies"]) { uint32_t di = (uint32_t)rn_stitch_index(list, d); [depStore appendBytes:&di length:sizeof(di)]; rn->ndeps++; }
        } else return [NSString stringWithFormat:@"a node of class %s", class_getName(object_getClass(n))];
        if (list.count != nn) return @"the graph has nodes that nothing lists (internal error)";
    }
    for (NSUInteger i = 0; i < nn; i++) {
        nodes[i].args = (const rn_air_stitch_arg *)((const uint8_t *)argStore.bytes) + [argOff[i] unsignedIntegerValue];
        nodes[i].deps = (const uint32_t *)((const uint8_t *)depStore.bytes) + [depOff[i] unsignedIntegerValue];
    }
    if (isFunction) {
        NSMutableData *dfStore = [NSMutableData dataWithLength:sizeof(rn_air_dag_fn) * MAX(fnObjs.count, 1)];
        NSMutableArray<NSMutableData *> *dcStore = [NSMutableArray array];
        rn_air_dag_fn *dfs = dfStore.mutableBytes;
        unsigned ndf = 0;
        for (RedNaviMTLFunction *f in fnObjs) {
            if (![f isKindOfClass:[RedNaviMTLFunction class]]) return [NSString stringWithFormat:@"function %@ is not from a RedNavi library", [(id)f name]];
            [dcStore addObject:[NSMutableData dataWithLength:sizeof(rn_air_const) * rn_fc_room(f->fcs)]];
            rn_air_const *c = dcStore.lastObject.mutableBytes;
            const unsigned nc = rn_fc_array(f->fcs, c);
            dfs[ndf++] = (rn_air_dag_fn){f.name.UTF8String, f->name.UTF8String, f->bitcode.bytes, f->bitcode.length, c, nc};
        }
        const int output = outNode ? (int)[list indexOfObjectIdenticalTo:outNode] : -1;
        // The function stitched from the same graph over the same functions is kept: MPS (MPSLibrary::CreateUberShaderKey) stitches the same graph at every encode of a
        // convolution (Geekbench's Photo Filter spent about 40% of its main thread here on 2026-12-14), and a new function each time also missed rn_linked_kernel's link cache.
        static NSMutableDictionary<NSArray *, RedNaviMTLFunction *> *fcache; static pthread_mutex_t fcm = PTHREAD_MUTEX_INITIALIZER;
        NSMutableArray *fkey = getenv("RN_NO_STITCHCACHE") ? nil : [NSMutableArray arrayWithObjects:kernel, dev ?: (id)[NSNull null], @(output), nil];
        if (fkey) {
            NSMutableData *g = [NSMutableData data];
            for (NSUInteger i = 0; i < nn; i++) {
                const char *nm = nodes[i].name ? nodes[i].name : "";
                [g appendBytes:nm length:strlen(nm) + 1];
                [g appendBytes:&nodes[i].condition length:sizeof(nodes[i].condition)];
                [g appendBytes:&nodes[i].nargs length:sizeof(nodes[i].nargs)];
                for (uint32_t j = 0; j < nodes[i].nargs; j++) {       // field by field: the struct's padding is not initialized
                    const rn_air_stitch_arg *x = &nodes[i].args[j];
                    const uint64_t w[4] = {(uint64_t)x->kind, (uint64_t)x->a, (uint64_t)x->b, (uint64_t)x->c};
                    [g appendBytes:w length:sizeof(w)];
                }
                [g appendBytes:&nodes[i].ndeps length:sizeof(nodes[i].ndeps)];
                if (nodes[i].ndeps) [g appendBytes:nodes[i].deps length:sizeof(uint32_t) * nodes[i].ndeps];
            }
            [fkey addObject:g];
            for (RedNaviMTLFunction *f in fnObjs) { [fkey addObject:f->name ?: @""]; [fkey addObject:f.name ?: @""]; [fkey addObject:f->bitcode ?: [NSData data]]; [fkey addObject:f->fcs ?: @[]]; }
            pthread_mutex_lock(&fcm); RedNaviMTLFunction *hit = fcache[fkey]; pthread_mutex_unlock(&fcm);
            if (getenv("RN_STITCH_LOG")) { static unsigned said; if (said++ < 100000) { NSMutableString *m = [NSMutableString string];
                if (!hit) for (RedNaviMTLFunction *f in fnObjs) [m appendFormat:@" %@:%lx:%lx", f.name, (unsigned long)f->bitcode.hash, (unsigned long)[f->fcs description].hash];
                fprintf(stderr, "rnstitch %s %s nodes %lu fns %lu size %lu g %lx%s\n", kernel.UTF8String, hit ? "hit" : "miss", (unsigned long)nn, (unsigned long)fnObjs.count, (unsigned long)fcache.count, (unsigned long)[fkey[3] hash], m.UTF8String); } }
            if (hit) { *out = hit; return nil; }
        }
        char *text = NULL, err[400] = "";
        size_t tb = 0;
        if (rn_air_stitch_function(NULL, kernel.UTF8String, dfs, ndf, nodes, (unsigned)nn, output, &text, &tb, err, sizeof(err))) return [NSString stringWithUTF8String:err];
        RedNaviMTLFunction *f = [RedNaviMTLFunction new];
        f->name = kernel; f->type = MTLFunctionTypeVisible; f->bitcode = [NSData dataWithBytes:text length:tb]; f->dev = dev; f->deps = rn_static_deps(fnObjs, YES);
        rn_air_stitch_free(text);
        if (fkey) {
            pthread_mutex_lock(&fcm);
            if (!fcache) fcache = [NSMutableDictionary new];
            if (fcache.count >= 4096) [fcache removeAllObjects];
            fcache[[fkey copy]] = f;
            pthread_mutex_unlock(&fcm);
        }
        *out = f;
        return nil;
    }
    NSMutableData *fnStore = [NSMutableData dataWithLength:sizeof(rn_air_stitch_fn) * MAX(fnObjs.count, 1)];
    rn_air_stitch_fn *fns = fnStore.mutableBytes;
    unsigned nf = 0;
    // The function constants the stitchable functions were specialized with (CoreImage's coreimage::_texture2D_is_normalized, say) apply to the one kernel: they are merged, and two
    // functions that give one constant different values cannot be stitched together.
    NSMutableDictionary<id, NSDictionary *> *constants = [NSMutableDictionary dictionary];
    for (RedNaviMTLFunction *f in fnObjs) {
        if (![f isKindOfClass:[RedNaviMTLFunction class]]) return [NSString stringWithFormat:@"function %@ is not from a RedNavi library", [(id)f name]];
        fns[nf++] = (rn_air_stitch_fn){f->name.UTF8String, f->bitcode.bytes, f->bitcode.length};
        for (NSDictionary *c in f->fcs) {
            id key = c[@"index"] ? (id)c[@"index"] : (id)c[@"name"];
            NSDictionary *old = constants[key];
            if (old && ![old[@"data"] isEqual:c[@"data"]]) return [NSString stringWithFormat:@"function constant %@ has two values among the stitched functions", key];
            constants[key] = c;
        }
    }
    char *text = NULL, err[400] = "";
    size_t tb = 0;
    if (rn_air_stitch(NULL, kernel.UTF8String, fns, nf, nodes, (unsigned)nn, &text, &tb, err, sizeof(err))) return [NSString stringWithUTF8String:err];
    RedNaviMTLFunction *f = [RedNaviMTLFunction new];
    f->name = kernel; f->type = MTLFunctionTypeKernel; f->bitcode = [NSData dataWithBytes:text length:tb]; f->dev = dev; f->fcs = constants.count ? constants.allValues : nil;
    rn_air_stitch_free(text);
    *out = f;
    return nil;
}

// The functions with those of source libraries (newLibraryWithSource:, which CoreImage compiles +kernelWithString: with) replaced by ours; one that cannot be stays as it is.
static RedNaviMTLFunction *rn_source_function(id f, id<MTLDevice> dev);
static NSMutableArray *rn_own_functions(NSArray *fns, id<MTLDevice> dev) {
    NSMutableArray *out = [NSMutableArray arrayWithCapacity:fns.count];
    for (id f in fns) [out addObject:([f isKindOfClass:[RedNaviMTLFunction class]] ? nil : rn_source_function(f, dev)) ?: f];
    return out;
}

static id rn_stitched_library(id<MTLDevice> dev, id desc, NSError **error) {
    if (error) *error = nil;
    NSArray *fnObjs = rn_own_functions([desc valueForKey:@"functions"], dev);
    RedNaviMTLLibrary *lib = [RedNaviMTLLibrary new];
    lib->dev = dev; lib->funcs = [NSMutableDictionary new];
    NSMutableArray *names = [NSMutableArray new];
    NSString *why = nil;
    for (id g in [desc valueForKey:@"functionGraphs"]) {
        RedNaviMTLFunction *f = nil;
        why = rn_stitch_graph(dev, g, fnObjs, &f);
        if (why) break;
        lib->funcs[f->name] = f;
        [names addObject:f->name];
    }
    if (!why && !names.count) why = @"no function graphs";
    if (why) {
        rn_log("newLibraryWithStitchedDescriptor: %s", why.UTF8String);
        if (error) *error = [NSError errorWithDomain:MTLLibraryErrorDomain code:MTLLibraryErrorUnsupported userInfo:@{NSLocalizedDescriptionKey: [NSString stringWithFormat:@"RedNavi cannot stitch this graph: %@", why]}];
        return nil;
    }
    lib->names = names;
    rn_log("newLibraryWithStitchedDescriptor: %lu kernels [%s]", (unsigned long)names.count, [names componentsJoinedByString:@" "].UTF8String);
    return lib;
}

// ------------------------------------------------------------------------------------------------------------------------------------ DAG libraries
// MetalPerformanceShaders builds the pieces of its uber-shaders with the private newLibraryWithDAG:functions:error: (shapes found with tools/mps_dag_dump.m on a Mac with a real GPU). The DAG
// is text: DAGS { name { ALWAYS_INLINE; NODE(id) : FUNCTION(f), INPUT(n), NODE(id); ... OUTPUT(id) : FUNCTION(f), ...; } ... }, where f is the (specialized) name of one of the
// functions given, INPUT(n) the DAG function's argument n and NODE(id) the result of an earlier node; OUTPUT marks the node whose value the function returns (a DAG without one returns
// nothing). Each DAG becomes a visible function (MTLFunctionTypeVisible) whose "bitcode" is the LLVM text rn_air_stitch_function makes; MPS then passes them to a compute pipeline as
// linked functions (rn_linked_kernel).
static NSString *rn_dag_function(id<MTLDevice> dev, NSString *dname, NSString *body, NSArray *fnObjs, RedNaviMTLFunction *__autoreleasing *out) {
    NSMutableArray<NSString *> *ids = [NSMutableArray array];
    NSMutableArray<NSString *> *callees = [NSMutableArray array];
    NSMutableArray<NSArray<NSString *> *> *argLists = [NSMutableArray array];
    int output = -1;
    for (NSString *raw in [body componentsSeparatedByString:@";"]) {
        NSString *st = [raw stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceAndNewlineCharacterSet];
        if (!st.length || [st isEqualToString:@"ALWAYS_INLINE"]) continue;
        const BOOL isOut = [st hasPrefix:@"OUTPUT("];
        if (!isOut && ![st hasPrefix:@"NODE("]) return [NSString stringWithFormat:@"DAG statement \"%@\"", st];
        NSRange close = [st rangeOfString:@")"], colon = [st rangeOfString:@":"];
        if (close.location == NSNotFound || colon.location == NSNotFound || colon.location < close.location) return [NSString stringWithFormat:@"DAG statement \"%@\"", st];
        const NSUInteger open = isOut ? 7 : 5;
        NSString *nid = [st substringWithRange:NSMakeRange(open, close.location - open)];
        NSMutableArray<NSString *> *parts = [NSMutableArray array];
        for (NSString *p in [[st substringFromIndex:colon.location + 1] componentsSeparatedByString:@","]) [parts addObject:[p stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceAndNewlineCharacterSet]];
        if (!parts.count || ![parts[0] hasPrefix:@"FUNCTION("] || ![parts[0] hasSuffix:@")"]) return [NSString stringWithFormat:@"DAG statement \"%@\" names no function", st];
        if (isOut) output = (int)ids.count;
        [ids addObject:nid];
        [callees addObject:[parts[0] substringWithRange:NSMakeRange(9, parts[0].length - 10)]];
        [argLists addObject:[parts subarrayWithRange:NSMakeRange(1, parts.count - 1)]];
    }
    const NSUInteger nn = ids.count;
    if (!nn) return @"an empty DAG";
    NSUInteger totalArgs = 0;
    for (NSArray *l in argLists) totalArgs += l.count;
    NSMutableData *argStore = [NSMutableData dataWithLength:sizeof(rn_air_stitch_arg) * MAX((NSUInteger)1, totalArgs)];
    NSMutableData *nodeStore = [NSMutableData dataWithLength:sizeof(rn_air_stitch_node) * nn];
    rn_air_stitch_arg *args = argStore.mutableBytes;
    rn_air_stitch_node *nodes = nodeStore.mutableBytes;
    NSUInteger na = 0;
    for (NSUInteger i = 0; i < nn; i++) {
        nodes[i] = (rn_air_stitch_node){callees[i].UTF8String, 0, &args[na], (uint32_t)argLists[i].count, NULL, 0};
        for (NSString *a in argLists[i]) {
            if (![a hasSuffix:@")"]) return [NSString stringWithFormat:@"DAG argument \"%@\"", a];
            if ([a hasPrefix:@"INPUT("]) args[na++] = (rn_air_stitch_arg){9, (uint32_t)[[a substringWithRange:NSMakeRange(6, a.length - 7)] intValue], 0, 0};
            else if ([a hasPrefix:@"NODE("]) {
                NSUInteger j = [ids indexOfObject:[a substringWithRange:NSMakeRange(5, a.length - 6)]];
                if (j == NSNotFound || j >= i) return [NSString stringWithFormat:@"DAG argument \"%@\" is not an earlier node", a];
                args[na++] = (rn_air_stitch_arg){0, (uint32_t)j, 0, 0};
            } else return [NSString stringWithFormat:@"DAG argument \"%@\"", a];
        }
    }
    // the functions, under the name the DAG uses (the specialized name), with the symbol in their bitcode and their constants
    NSMutableData *fnStore = [NSMutableData dataWithLength:sizeof(rn_air_dag_fn) * MAX(fnObjs.count, 1)];
    NSMutableArray<NSMutableData *> *constStore = [NSMutableArray array];
    rn_air_dag_fn *fns = fnStore.mutableBytes;
    unsigned nf = 0;
    for (RedNaviMTLFunction *f in fnObjs) {
        if (![f isKindOfClass:[RedNaviMTLFunction class]]) return [NSString stringWithFormat:@"function %@ is not from a RedNavi library", [(id)f name]];
        [constStore addObject:[NSMutableData dataWithLength:sizeof(rn_air_const) * rn_fc_room(f->fcs)]];
        rn_air_const *c = constStore.lastObject.mutableBytes;
        const unsigned nc = rn_fc_array(f->fcs, c);
        fns[nf++] = (rn_air_dag_fn){f.name.UTF8String, f->name.UTF8String, f->bitcode.bytes, f->bitcode.length, c, nc};
    }
    char *text = NULL, err[400] = "";
    size_t tb = 0;
    if (rn_air_stitch_function(NULL, dname.UTF8String, fns, nf, nodes, (unsigned)nn, output, &text, &tb, err, sizeof(err))) return [NSString stringWithFormat:@"%@: %s", dname, err];
    RedNaviMTLFunction *f = [RedNaviMTLFunction new];
    f->name = dname; f->type = MTLFunctionTypeVisible; f->bitcode = [NSData dataWithBytes:text length:tb]; f->dev = dev; f->deps = rn_static_deps(fnObjs, YES);
    rn_air_stitch_free(text);
    *out = f;
    return nil;
}

static id rn_dag_library_build(id<MTLDevice> dev, NSString *dag, NSArray *fnObjs, NSError **error);
// The library of the same DAG text over the same functions (name, bitcode, constants) is kept: MPS asks for it at every encode of an uber-shader key (Geekbench's MPSGraph
// convolutions stitched the same DAG again each time), and stitching parses and prints LLVM modules. The same library object also lets rn_linked_kernel find its link kept.
static id rn_dag_library(id<MTLDevice> dev, NSString *dag, NSArray *fnObjs, NSError **error) {
    static NSMutableDictionary<NSArray *, id> *cache; static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
    NSMutableArray *key = [NSMutableArray arrayWithObjects:dag ?: @"", dev ?: (id)[NSNull null], nil];
    for (RedNaviMTLFunction *f in fnObjs) {
        if (![f isKindOfClass:[RedNaviMTLFunction class]]) { key = nil; break; }
        [key addObject:f->name ?: @""]; [key addObject:f.name ?: @""]; [key addObject:f->bitcode ?: [NSData data]]; [key addObject:f->fcs ?: @[]];
    }
    if (getenv("RN_NO_DAGCACHE")) key = nil;
    if (key) {
        pthread_mutex_lock(&mu); id hit = cache[key]; pthread_mutex_unlock(&mu);
        if (getenv("RN_STITCH_LOG")) { static unsigned said; if (said++ < 100000) {
            NSMutableString *m = [NSMutableString string];
            if (0) for (RedNaviMTLFunction *f in fnObjs) [m appendFormat:@" %@/%@:%lx:%lu:%lx", f->name, f.name, (unsigned long)f->bitcode.hash, (unsigned long)f->bitcode.length, (unsigned long)[f->fcs description].hash];
            
            fprintf(stderr, "rndag %s %lu fns %lu %lx size %lu\n", hit ? "hit" : "miss", (unsigned long)dag.length, (unsigned long)fnObjs.count, (unsigned long)dag.hash, (unsigned long)cache.count); (void)m; } }
        if (hit) { if (error) *error = nil; return hit; }
    }
    id lib = rn_dag_library_build(dev, dag, fnObjs, error);
    if (lib && key) {
        pthread_mutex_lock(&mu);
        if (!cache) cache = [NSMutableDictionary new];
        if (cache.count >= 4096) [cache removeAllObjects];
        cache[[key copy]] = lib;
        pthread_mutex_unlock(&mu);
    }
    return lib;
}
static id rn_dag_library_build(id<MTLDevice> dev, NSString *dag, NSArray *fnObjs, NSError **error) {
    if (error) *error = nil;
    fnObjs = rn_own_functions(fnObjs, dev);
    RedNaviMTLLibrary *lib = [RedNaviMTLLibrary new];
    lib->dev = dev; lib->funcs = [NSMutableDictionary new];
    NSMutableArray *names = [NSMutableArray new];
    NSString *why = nil;
    // the innermost blocks are the DAGs (the outer DAGS { } holds braces, so it does not match)
    NSRegularExpression *re = [NSRegularExpression regularExpressionWithPattern:@"([A-Za-z0-9_]+)\\s*\\{([^{}]*)\\}" options:0 error:nil];
    for (NSTextCheckingResult *m in [re matchesInString:dag options:0 range:NSMakeRange(0, dag.length)]) {
        RedNaviMTLFunction *f = nil;
        why = rn_dag_function(dev, [dag substringWithRange:[m rangeAtIndex:1]], [dag substringWithRange:[m rangeAtIndex:2]], fnObjs, &f);
        if (why) break;
        lib->funcs[f->name] = f;
        [names addObject:f->name];
    }
    if (!why && !names.count) why = @"no DAGs";
    if (why) {
        rn_log("newLibraryWithDAG: %s", why.UTF8String);
        if (error) *error = [NSError errorWithDomain:MTLLibraryErrorDomain code:MTLLibraryErrorUnsupported userInfo:@{NSLocalizedDescriptionKey: [NSString stringWithFormat:@"RedNavi cannot build this DAG: %@", why]}];
        return nil;
    }
    lib->names = names;
    rn_log("newLibraryWithDAG: %lu functions [%s]", (unsigned long)names.count, [names componentsJoinedByString:@" "].UTF8String);
    return lib;
}

// The kernel of a compute pipeline descriptor with its linked functions (MTLLinkedFunctions: visible functions of a DAG library, which the kernel calls through
// @<name>.MTL_VISIBLE_FN_REF declarations) linked into it: a copy of the kernel whose "bitcode" is the LLVM text of rn_air_link_visible, with the kernel's constants. Without linked
// functions it is the kernel itself.
static id rn_linked_kernel(id<MTLDevice> dev, MTLComputePipelineDescriptor *desc, NSError **error) {
    id k = desc.computeFunction;
    if (k && ![k isKindOfClass:[RedNaviMTLFunction class]]) { RedNaviMTLFunction *s = rn_source_function(k, dev); if (s) k = s; }       // a function of a source library
    MTLLinkedFunctions *lf = desc.linkedFunctions;
    NSMutableArray *all = [NSMutableArray array];
    if (lf.functions) [all addObjectsFromArray:lf.functions];
    if (lf.privateFunctions) [all addObjectsFromArray:lf.privateFunctions];
    if (getenv("RN_LOG_LINKED") || lf.binaryFunctions.count || lf.groups.count || desc.preloadedLibraries.count)
        rn_log("compute pipeline for %s: linked functions %lu, private %lu, binary %lu, groups %lu, preloaded libraries %lu", [[k name] UTF8String], (unsigned long)lf.functions.count,
               (unsigned long)lf.privateFunctions.count, (unsigned long)lf.binaryFunctions.count, (unsigned long)lf.groups.count, (unsigned long)desc.preloadedLibraries.count);
    all = rn_own_functions(all, dev);
    if (!all.count || ![k isKindOfClass:[RedNaviMTLFunction class]]) return k;
    RedNaviMTLFunction *kf = k;
    [all addObjectsFromArray:rn_static_deps(all, NO)];       // not the kernel's own references: those are what the pipeline links (and stubs when absent)
    NSMutableData *fnStore = [NSMutableData dataWithLength:sizeof(rn_air_stitch_fn) * all.count];
    rn_air_stitch_fn *fns = fnStore.mutableBytes;
    unsigned nf = 0;
    NSString *why = nil;
    for (RedNaviMTLFunction *f in all) {
        if (![f isKindOfClass:[RedNaviMTLFunction class]]) { why = [NSString stringWithFormat:@"linked function %@ is not from a RedNavi library", [(id)f name]]; break; }
        fns[nf++] = (rn_air_stitch_fn){f.name.UTF8String, f->bitcode.bytes, f->bitcode.length};
    }
    // The linked text of the same kernel and functions (by name and bitcode, in order) is kept: MPS asks for the same pipeline again and again (Geekbench's MPSGraph convolutions
    // spent most of their encoding in this link), and the link does not depend on the function constants, which the copy below takes from the kernel each time.
    static NSMutableDictionary<NSArray *, NSData *> *linkCache; static pthread_mutex_t lcm = PTHREAD_MUTEX_INITIALIZER;
    NSMutableArray *key = nil;
    if (!why && !getenv("RN_NO_LINKCACHE")) {
        key = [NSMutableArray arrayWithObjects:kf->name ?: @"", kf->bitcode ?: [NSData data], nil];
        for (unsigned i = 0; i < nf; i++) { RedNaviMTLFunction *f = all[i]; [key addObject:f->name ?: @""]; [key addObject:f->bitcode ?: [NSData data]]; }
        pthread_mutex_lock(&lcm);
        NSData *hit = linkCache[key];
        pthread_mutex_unlock(&lcm);
        if (getenv("RN_STITCH_LOG")) { static unsigned said; if (said++ < 100000) fprintf(stderr, "rnlink %s %s fns %u\n", kf->name.UTF8String, hit ? "hit" : "miss", nf); }
        if (hit) {
            RedNaviMTLFunction *c = [RedNaviMTLFunction new];
            c->name = kf->name; c->sname = kf->sname; c->type = kf->type; c->dev = kf->dev; c->fcs = kf->fcs; c->bitcode = hit;
            c->linkedFns = [all copy];
            return c;
        }
    }
    char *text = NULL, err[400] = "";
    size_t tb = 0;
    if (!why && rn_air_link_runtime(NULL, kf->bitcode.bytes, kf->bitcode.length, fns, nf, &text, &tb, err, sizeof(err))) why = [NSString stringWithUTF8String:err];
    if (!why && key) {
        NSData *t = [NSData dataWithBytes:text length:tb];
        pthread_mutex_lock(&lcm);
        if (!linkCache) linkCache = [NSMutableDictionary new];
        if (linkCache.count >= 4096) [linkCache removeAllObjects];
        linkCache[[key copy]] = t;
        pthread_mutex_unlock(&lcm);
    }
    if (why) {
        rn_log("compute pipeline for %s: linking its functions failed: %s", kf->name.UTF8String, why.UTF8String);
        if (error) *error = [NSError errorWithDomain:MTLLibraryErrorDomain code:MTLLibraryErrorInternal userInfo:@{NSLocalizedDescriptionKey: why}];
        return nil;
    }
    if (getenv("RN_DUMP_LINKED")) {
        // the linked kernel and the names it was given, for debugging: /tmp/rednavi-linked-<kernel>.ll
        NSMutableString *head = [NSMutableString stringWithString:@"; linked functions:"];
        for (unsigned i = 0; i < nf; i++) [head appendFormat:@" %s", fns[i].name];
        [head appendString:@"\n"];
        NSMutableData *d = [[head dataUsingEncoding:NSUTF8StringEncoding] mutableCopy];
        [d appendBytes:text length:tb];
        NSString *safe = [[kf->name componentsSeparatedByCharactersInSet:[NSCharacterSet characterSetWithCharactersInString:@"/: "]] componentsJoinedByString:@"_"];
        [d writeToFile:[NSString stringWithFormat:@"/tmp/rednavi-linked-%@.ll", safe] atomically:NO];
    }
    RedNaviMTLFunction *c = [RedNaviMTLFunction new];
    c->name = kf->name; c->sname = kf->sname; c->type = kf->type; c->dev = kf->dev; c->fcs = kf->fcs; c->bitcode = [NSData dataWithBytes:text length:tb];
    c->linkedFns = [all copy];
    rn_air_stitch_free(text);
    return c;
}

// A compute pipeline state from a function of a library: the function's bitcode goes to the translator (rn_air.h), the SPIR-V to RADV.
static RedNaviMTLFunction *rn_source_function(id f, id<MTLDevice> dev);
static id rn_pso_build(id<MTLDevice> dev, RedNaviMTLFunction *f, const rn_air_tg_length *tgs, unsigned ntgs, NSError **error);
static id rn_pso_from_function(id<MTLDevice> dev, id fobj, NSError **error) {
    RedNaviMTLFunction *f = (RedNaviMTLFunction *)fobj;
    if (f && ![f isKindOfClass:[RedNaviMTLFunction class]]) { RedNaviMTLFunction *s = rn_source_function(fobj, dev); if (s) f = s; }
    return rn_pso_build(dev, f, NULL, 0, error);
}

static RedNaviMTLComputePipelineState *rn_pso_for_tg(RedNaviMTLComputePipelineState *p, const uint32_t *tgLen) {
    // the lengths set for every index are passed on: the translator applies the ones of the kernel's threadgroup buffers
    BOOL same = YES;
    for (unsigned k = 0; k < RN_TG_SLOTS; k++) if (tgLen[k] != p->tgBuilt[k]) same = NO;
    if (same || !p->src) return p;
    uint32_t want[RN_TG_SLOTS]; memcpy(want, tgLen, sizeof(want));
    NSData *key = [NSData dataWithBytes:want length:sizeof(want)];
    @synchronized (p) {
        RedNaviMTLComputePipelineState *v = p->variants[key];
        if (v) return v;
        rn_air_tg_length tgs[RN_TG_SLOTS]; unsigned n = 0;
        for (unsigned k = 0; k < RN_TG_SLOTS; k++) if (want[k]) tgs[n++] = (rn_air_tg_length){k, want[k]};
        NSError *e = nil;
        v = rn_pso_build(p->dev, (RedNaviMTLFunction *)p->src, tgs, n, &e);
        if (!v) { rn_log("%s: no pipeline for the threadgroup lengths set, the default lengths are used", p->fname.UTF8String); v = p; }
        else rn_log("%s: pipeline built for threadgroup lengths %u %u %u (indices 0-2; %u threadgroup buffers reported, %u in the variant)", p->fname.UTF8String, want[0], want[1], want[2], p->ntg, v->ntg);
        if (!p->variants) p->variants = [NSMutableDictionary dictionary];
        p->variants[key] = v;
        return v;
    }
}

// Compute pipeline states, by what the module depends on: the bitcode (by content), the entry name, the constant values and the threadgroup lengths. Translating a kernel and
// compiling it for the card costs tens to hundreds of milliseconds, and Geekbench and MetalPerformanceShaders ask for the same kernels again at every iteration (a CPU sample of
// 2026-11-26: about 60% of the main thread in the AI workloads). The same request is answered with the same object; the first 4096 are kept until the process ends.
// Off with the file /Users/Shared/rednavi-nopsocache.
static NSData *rn_pso_key(id<MTLDevice> dev, RedNaviMTLFunction *f, const rn_air_const *fcc, unsigned nfc, const rn_air_tg_length *tgs, unsigned ntgs) {
    NSMutableData *key = [NSMutableData data];
    const uint8_t *bc = f->bitcode.bytes; const size_t bcl = f->bitcode.length;
    uint64_t h1 = 14695981039346656037ull, h2 = 0x9e3779b97f4a7c15ull;          // two hashes of the bitcode (it is a new NSData for every function object)
    for (size_t i = 0; i < bcl; i += 8) { uint64_t w = 0; memcpy(&w, bc + i, bcl - i < 8 ? bcl - i : 8); h1 = (h1 ^ w) * 1099511628211ull; h2 = ((h2 << 7 | h2 >> 57) + w) * 0xff51afd7ed558ccdull; }
    const void *dv = (__bridge const void *)dev; const char *nm = f->name.UTF8String;
    [key appendBytes:&dv length:sizeof(dv)]; [key appendBytes:&h1 length:8]; [key appendBytes:&h2 length:8]; [key appendBytes:&bcl length:sizeof(bcl)]; [key appendBytes:nm length:strlen(nm) + 1];
    [key appendBytes:&nfc length:sizeof(nfc)];
    for (unsigned c = 0; c < nfc; c++) {
        [key appendBytes:&fcc[c].index length:sizeof(int32_t)];
        const char *cn = fcc[c].name ? fcc[c].name : ""; [key appendBytes:cn length:strlen(cn) + 1];
        [key appendBytes:&fcc[c].size length:sizeof(uint32_t)]; [key appendBytes:fcc[c].data length:fcc[c].size];
    }
    for (unsigned t = 0; t < ntgs; t++) { [key appendBytes:&tgs[t].index length:sizeof(tgs[t].index)]; [key appendBytes:&tgs[t].bytes length:sizeof(tgs[t].bytes)]; }
    return key;
}
static NSMutableDictionary<NSData *, id> *rn_pso_cache(void) { static NSMutableDictionary *c; static dispatch_once_t o; dispatch_once(&o, ^{ c = [NSMutableDictionary new]; }); return c; }
static NSMutableDictionary<NSData *, dispatch_semaphore_t> *rn_pso_inflight(void) { static NSMutableDictionary *c; static dispatch_once_t o; dispatch_once(&o, ^{ c = [NSMutableDictionary new]; }); return c; }

static id rn_pso_build(id<MTLDevice> dev, RedNaviMTLFunction *f, const rn_air_tg_length *tgs, unsigned ntgs, NSError **error) {
    if (error) *error = nil;
    NSString *why = nil;
    NSData *key = nil;
    dispatch_semaphore_t inflightSem = nil;
    if (![f isKindOfClass:[RedNaviMTLFunction class]]) why = @"the function is not from a RedNavi library";
    else if (f->type != MTLFunctionTypeKernel) why = @"only kernel functions are supported";
    rn_vk *vk = why ? NULL : rn_vk_shared();
    if (!why && !vk) why = @"RADV is not available";
    if (!why) {
        char err[300] = "";
        uint32_t *spv = NULL;
        size_t spvBytes = 0;
        rn_air_kernel_info info;
        memset(&info, 0, sizeof(info));
        rn_air_const fcc[rn_fc_room(f->fcs)];
    const unsigned nfc = rn_fc_array(f->fcs, fcc);
    // WindowServer does not share pipelines: it does not batch dispatches, and a module has one descriptor set that two of its threads could rewrite.
    static int nocache = -1; if (nocache < 0) nocache = rn_is_ws() || access("/Users/Shared/rednavi-nopsocache", F_OK) == 0;
    key = nocache ? nil : rn_pso_key(dev, f, fcc, nfc, tgs, ntgs);
    if (key) {
        NSMutableDictionary *pc = rn_pso_cache();
        NSMutableDictionary *inf = rn_pso_inflight();
        for (;;) {
            dispatch_semaphore_t waitSem = nil;
            id hit = nil;
            @synchronized (pc) {
                hit = pc[key];
                if (!hit) {
                    waitSem = inf[key];
                    if (!waitSem) { inflightSem = dispatch_semaphore_create(0); inf[key] = inflightSem; }
                }
            }
            if (hit) {
                if ([hit isKindOfClass:[NSString class]]) {
                    if (error) *error = [NSError errorWithDomain:MTLLibraryErrorDomain code:MTLLibraryErrorInternal userInfo:@{NSLocalizedDescriptionKey: (NSString *)hit}];
                    return nil;
                }
                return hit;
            }
            if (!waitSem) break;
            dispatch_semaphore_wait(waitSem, DISPATCH_TIME_FOREVER);
            dispatch_semaphore_signal(waitSem);
        }
    }
    if (rn_air_translate_stage_tg(NULL, RN_AIR_KERNEL, f->bitcode.bytes, f->bitcode.length, f->name.UTF8String, fcc, nfc, tgs, ntgs, &info, &spv, &spvBytes, err, sizeof(err))) {
            why = [NSString stringWithUTF8String:err];
        } else {
            if (getenv("RN_DUMP_CS")) {                      // debugging: the SPIR-V of a translated kernel and its bindings, to read with spirv-dis
                char fp[PATH_MAX]; snprintf(fp, sizeof fp, "%s/%s.spv", getenv("RN_DUMP_CS"), f->name.UTF8String);
                [[NSData dataWithBytes:spv length:spvBytes] writeToFile:@(fp) atomically:NO];
                for (unsigned i = 0; i < info.binding_count; i++) rn_log("kernel %s binding %u: kind %u index %u descriptor %u dim %x", f->name.UTF8String, i, info.bindings[i].kind, info.bindings[i].metal_index, info.bindings[i].binding, info.bindings[i].dim);
            }
            rn_vk_binding binds[RN_VK_MAX_BINDINGS];
            rn_vk_sampler_desc sds[RN_VK_MAX_BINDINGS];
            // a threadgroup buffer (kind 7, [[threadgroup(n)]]) has no descriptor: the module holds it, at the length given in tgs or the translator's default (2048 bytes)
            unsigned ntg = 0;
            {
                unsigned k = 0;
                for (unsigned i = 0; i < info.binding_count && i < RN_AIR_MAX_BINDINGS; i++) {
                    if (info.bindings[i].kind != 7) info.bindings[k++] = info.bindings[i];
                    else ntg++;
                }
                info.binding_count = k;
            }
            unsigned n = info.binding_count < RN_VK_MAX_BINDINGS ? info.binding_count : RN_VK_MAX_BINDINGS;
            for (unsigned i = 0; i < n; i++) {
                const rn_air_binding *ab = &info.bindings[i];
                binds[i] = (rn_vk_binding){ab->binding, ab->writable, ab->kind, NULL, ab->array_element, ab->array_count};
                if (ab->kind == RN_AIR_STATIC_SAMPLER) {
                    // a pixel-coordinate constexpr sampler: the translator divides the coordinate by the texture size or fetches the texels itself, so the VkSampler is a normalized one
                    sds[i] = (rn_vk_sampler_desc){ab->min_filter, ab->mag_filter, ab->mip_filter, {ab->address[0], ab->address[1], ab->address[2]}, 0, ab->border, ab->lod_min, ab->lod_max};
                    binds[i].sampler = &sds[i];
                }
            }
            rn_vk_compute *c = n ? rn_vk_compute_create(vk, spv, spvBytes, n, binds, info.dispatch_push_bytes, 2) : NULL;
            rn_air_free(spv, spvBytes);
            if (!c) why = n ? @"RADV refused the translated module" : @"the kernel uses no resources";
            else {
                RedNaviMTLComputePipelineState *p = [RedNaviMTLComputePipelineState new];
                p->c = c; p->nbind = n; p->push = 0; p->pushIndex = 0xffffffffu; p->spec = YES; p->dyn = YES; p->dev = dev; p->fname = f->name;
                p->ntg = ntg; p->src = f;
                for (unsigned t = 0; t < ntgs; t++) if (tgs[t].index < RN_TG_SLOTS) p->tgBuilt[tgs[t].index] = tgs[t].bytes;
                for (unsigned i = 0; i < n; i++) { p->metalIndex[i] = info.bindings[i].metal_index; p->kind[i] = info.bindings[i].kind | (info.bindings[i].dim << 8); }   // dimension in the upper bits, as for render pipelines
                for (int i = 0; i < 3; i++) p->localSize[i] = info.local_size[i];
                if (key) {
                    NSMutableDictionary *pc = rn_pso_cache();
                    NSMutableDictionary *inf = rn_pso_inflight();
                    id ret = p;
                    @synchronized (pc) {
                        if (pc[key] && ![pc[key] isKindOfClass:[NSString class]]) ret = pc[key];
                        else {
                            if (pc.count < 4096) pc[key] = p;
                            if (pc.count % 100 == 0) rn_log("compute pipeline cache: %lu pipelines", (unsigned long)pc.count);
                        }
                        if (inflightSem) [inf removeObjectForKey:key];
                    }
                    if (inflightSem) dispatch_semaphore_signal(inflightSem);
                    return ret;
                }
                return p;
            }
        }
    }
    if (key) {
        NSMutableDictionary *pc = rn_pso_cache();
        NSMutableDictionary *inf = rn_pso_inflight();
        @synchronized (pc) {
            if (why && pc.count < 4096) pc[key] = why;
            if (inflightSem) [inf removeObjectForKey:key];
        }
        if (inflightSem) dispatch_semaphore_signal(inflightSem);
    }
    rn_log("compute pipeline for %s failed: %s", [f isKindOfClass:[RedNaviMTLFunction class]] ? f->name.UTF8String : "?", why.UTF8String);
    // Debugging: with the file /Users/Shared/rednavi-dumpfail present, the bitcode of a function that did not translate goes to /Users/Shared/rnfail/<name>-<size>.bc
    // (once per name and size), to be fed to the translator on another machine.
    if ([f isKindOfClass:[RedNaviMTLFunction class]] && ((RedNaviMTLFunction *)f)->bitcode.length && access("/Users/Shared/rednavi-dumpfail", F_OK) == 0) {
        RedNaviMTLFunction *ff = (RedNaviMTLFunction *)f;
        mkdir("/Users/Shared/rnfail", 0777);
        NSString *path = [NSString stringWithFormat:@"/Users/Shared/rnfail/%@-%lu.bc", ff->name, (unsigned long)ff->bitcode.length];
        if (access(path.UTF8String, F_OK) != 0) { [ff->bitcode writeToFile:path atomically:YES]; rn_log("bitcode of %s written to %s (%lu function constants)", ff->name.UTF8String, path.UTF8String, (unsigned long)ff->fcs.count); }
    }
    if (error) *error = [NSError errorWithDomain:MTLLibraryErrorDomain code:MTLLibraryErrorInternal userInfo:@{NSLocalizedDescriptionKey: why}];
    return nil;
}

// The pipeline reflection (MTLRenderPipelineReflection): its vertexArguments and fragmentArguments, one RNArgument (an MTLArgument and MTLBinding look-alike) per buffer, texture and
// sampler of the stage. AppleMetalOpenGLRenderer asks for it and binds only the arguments it lists.
@interface RNArgument : NSObject { @public NSDictionary *d; NSString *name_; id desc; }
@end
@implementation RNArgument
+ (void)initialize { if (self == [RNArgument class]) rn_add_default_resolver(self); }
- (NSString *)name { return name_; }
- (MTLArgumentType)type { return (MTLArgumentType)[d[@"type"] unsignedIntegerValue]; }
- (NSUInteger)index { return [d[@"index"] unsignedIntegerValue]; }
- (BOOL)isActive { return YES; }
- (BOOL)isUsed { return YES; }
- (BOOL)isArgument { return NO; }
- (id)dataTypeDescription { return desc; }                      // visible functions only (rn_visible_reflection.inc)
- (MTLBindingAccess)access { return d[@"access"] ? (MTLBindingAccess)[d[@"access"] unsignedIntegerValue] : [d[@"writable"] boolValue] ? MTLBindingAccessReadWrite : MTLBindingAccessReadOnly; }
- (NSUInteger)bufferAlignment { return 16; }
- (NSUInteger)bufferDataSize { return [d[@"size"] unsignedIntegerValue]; }
- (MTLDataType)bufferDataType { return self.type == MTLArgumentTypeBuffer ? MTLDataTypeStruct : MTLDataTypeNone; }
- (MTLStructType *)bufferStructType { return nil; }
- (MTLPointerType *)bufferPointerType { return nil; }
- (MTLTextureType)textureType { return (MTLTextureType)[d[@"textureType"] unsignedIntegerValue]; }
- (MTLDataType)textureDataType { return self.type == MTLArgumentTypeTexture ? (MTLDataType)[d[@"dataType"] unsignedIntegerValue] : MTLDataTypeNone; }
- (BOOL)isDepthTexture { return [d[@"depth"] boolValue]; }
- (NSUInteger)arrayLength { return 1; }
- (NSUInteger)threadgroupMemoryAlignment { return 0; }
- (NSUInteger)threadgroupMemoryDataSize { return 0; }
@end
@interface RNRenderReflection : NSObject { @public NSArray *stage[2]; }
@end
@implementation RNRenderReflection
+ (void)initialize { if (self == [RNRenderReflection class]) rn_add_default_resolver(self); }
- (NSArray *)vertexArguments { return stage[0]; }
- (NSArray *)fragmentArguments { return stage[1]; }
- (NSArray *)vertexBindings { return stage[0]; }
- (NSArray *)fragmentBindings { return stage[1]; }
- (NSArray *)tileArguments { return @[]; }
- (NSArray *)tileBindings { return @[]; }
@end
static id rn_render_reflection(id pso) {
    if (![pso isKindOfClass:[RedNaviMTLRenderPipelineState class]]) return nil;
    RedNaviMTLRenderPipelineState *p = pso;
    RNRenderReflection *r = [RNRenderReflection new];
    for (int s = 0; s < 2; s++) {
        NSMutableArray *a = [NSMutableArray array];
        for (NSDictionary *d in p->args[s]) {
            RNArgument *x = [RNArgument new];
            x->d = d;
            const unsigned t = [d[@"type"] unsignedIntValue], idx = [d[@"index"] unsignedIntValue];
            if ([d[@"gl"] boolValue]) {
                // The names AppleMetalOpenGLRenderer's processReflection looks for (2026-11-21, read from its binary): a stage prefix (vs_, fs_), then tex_<n> and smp_<n> for the
                // sampler of GL texture slot n (the AIR index), uniform_buffer for the program's default uniform block (AIR buffer 0) and ubo_<k> for uniform block k, which the
                // GL code generator puts at AIR buffer 18 + k (seen with Kitty: block 0 ColorTable at 18, block 1 CellRenderData at 19). Other buffers keep a plain name.
                const char *pf = s ? "fs_" : "vs_";
                if (t == MTLArgumentTypeTexture) x->name_ = [NSString stringWithFormat:@"%stex_%u", pf, idx];
                else if (t == MTLArgumentTypeSampler) x->name_ = [NSString stringWithFormat:@"%ssmp_%u", pf, idx];
                else if (idx == 0) x->name_ = [NSString stringWithFormat:@"%suniform_buffer", pf];
                else if (idx >= 18) x->name_ = [NSString stringWithFormat:@"%subo_%u", pf, idx - 18];
            }
            if (!x->name_) x->name_ = [NSString stringWithFormat:@"%s%u", t == MTLArgumentTypeBuffer ? "buffer" : t == MTLArgumentTypeTexture ? "texture" : "sampler", idx];
            [a addObject:x];
        }
        r->stage[s] = a;
    }
    return r;
}

// A render pipeline state from a descriptor: both functions go to the translator (vertex module in set 0, fragment module in set 1) and the Vulkan pipeline for triangles is built.
// Translating a function to SPIR-V costs a hash of the whole library bitcode, a read of the translator's disk cache and a copy of the module, and QuartzCore asks for the same function with
// the same constants again and again (the Launchpad animation: one 580 KB fragment module requested 77 times in 300 pipelines, 4 to 6 s of this in 5 s). The module is kept here by what it
// depends on: the bitcode (by content), the entry name, the stage and the constant values; about 96 MB at most, oldest out first.
// The caller gets the entry's own SPIR-V and info and must not free or change the module.
static NSArray *rn_translate_memo(int stage, NSData *bitcode, const char *entry, const rn_air_const *fcc, unsigned nfc, char *err, size_t errlen) {
    static NSMutableDictionary<NSData *, NSArray *> *cache; static NSMutableArray<NSData *> *order; static size_t total; static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
    NSMutableData *key = [NSMutableData data];
    // The bitcode is a new NSData for every function object QuartzCore makes, so it is known by content (64-bit FNV over its words), not by address.
    uint64_t bh = 14695981039346656037ull; const uint64_t *bw = bitcode.bytes; const size_t bcl = bitcode.length;
    for (size_t i = 0; i < bcl / 8; i++) bh = (bh ^ bw[i]) * 1099511628211ull;
    const int st = stage;
    [key appendBytes:&st length:sizeof(st)]; [key appendBytes:&bh length:sizeof(bh)]; [key appendBytes:&bcl length:sizeof(bcl)]; [key appendBytes:entry length:strlen(entry) + 1];
    for (unsigned c = 0; c < nfc; c++) {
        [key appendBytes:&fcc[c].index length:sizeof(int32_t)];
        if (fcc[c].name) [key appendBytes:fcc[c].name length:strlen(fcc[c].name) + 1];
        [key appendBytes:&fcc[c].size length:sizeof(uint32_t)]; [key appendBytes:fcc[c].data length:fcc[c].size];
    }
    pthread_mutex_lock(&mu);
    NSArray *hit = cache[key];
    pthread_mutex_unlock(&mu);
    if (hit) return hit;
    { NSMutableData *fk = [NSMutableData data]; for (unsigned c = 0; c < nfc; c++) { [fk appendBytes:&fcc[c].size length:4]; [fk appendBytes:fcc[c].data length:fcc[c].size]; }
      uint64_t fh = 14695981039346656037ull; for (NSUInteger i = 0; i < fk.length; i++) fh = (fh ^ ((const uint8_t *)fk.bytes)[i]) * 1099511628211ull;
      rn_log("translate miss: %s stage %d, bitcode %zu bytes hash %016llx, %u constants hash %016llx", entry, stage, bcl, (unsigned long long)bh, nfc, (unsigned long long)fh); }
    rn_air_kernel_info info; memset(&info, 0, sizeof(info));
    uint32_t *spv = NULL; size_t spvBytes = 0;
    const uint64_t t0 = clock_gettime_nsec_np(CLOCK_MONOTONIC);
    if (rn_air_translate_stage_fc(NULL, stage, bitcode.bytes, bitcode.length, entry, fcc, nfc, &info, &spv, &spvBytes, err, errlen)) return nil;
    rn_log("translated %s in %.1f ms (a disk cache hit is a few ms)", entry, (clock_gettime_nsec_np(CLOCK_MONOTONIC) - t0) / 1e6);
    NSArray *e = @[[NSNull null], [NSData dataWithBytes:spv length:spvBytes], [NSData dataWithBytes:&info length:sizeof(info)]];
    rn_air_free(spv, spvBytes);
    pthread_mutex_lock(&mu);
    if (!cache) { cache = [NSMutableDictionary new]; order = [NSMutableArray new]; }
    if (!cache[key]) {
        cache[key] = e; [order addObject:key]; total += spvBytes;
        while (total > ((size_t)96 << 20) && order.count > 1) { total -= [(NSData *)cache[order[0]][1] length]; [cache removeObjectForKey:order[0]]; [order removeObjectAtIndex:0]; }
    }
    pthread_mutex_unlock(&mu);
    return e;
}
static id rn_render_pso_from_descriptor_body(id<MTLDevice> dev, MTLRenderPipelineDescriptor *desc, NSError **error);
static id rn_render_pso_from_descriptor(id<MTLDevice> dev, MTLRenderPipelineDescriptor *desc, NSError **error) {
    const uint64_t ph5 = mach_absolute_time();
    id r = rn_render_pso_from_descriptor_body(dev, desc, error);
    rn_ph(5, ph5);
    return r;
}
// OpenGL (2026-11-21). AppleMetalOpenGLRenderer makes its functions with -newFunctionWithGLCoreIR:inputsDescription:functionType:, which the base class answers with an
// _MTLFunctionInternal whose bitcodeData (bitcodeType 1) is not LLVM bitcode but the request the GL front end left: a uint32 kind (1 vertex state, 2 fragment state, 3 a GLSL
// program, 4 an ARB program) and its data. Apple's own libGLVMPlugin turns it into an AIR module (oglCodeGenServiceGenerateIR, the entry MTLCompiler uses), Apple's LLVM writes it
// as bitcode, and the function goes on as one of our own: entry "#main", no function constants. Results are kept by request, since the renderer asks for the same functions again
// with every change of pipeline state.
// The part of the LLVM C API that reads the metadata of a module: from Apple's libLLVMContainer for the module it made (rn_gl_args), from the LLVM next to RADV for
// AIR bitcode (rn_visible_reflection.inc), which libLLVMContainer is too old to read.
typedef struct {
    unsigned (*nmd_count)(void *, const char *);
    void (*nmd_ops)(void *, const char *, void **);
    unsigned (*md_count)(void *);
    void (*md_ops)(void *, void **);
    const char *(*md_string)(void *, unsigned *);
    void *(*is_int)(void *);
    unsigned long long (*int_value)(void *);
} rn_llvm_md_api;
static rn_llvm_md_api rn_llvm_md;
static BOOL rn_llvm_md_ok;
static BOOL rn_llvm_md_load(rn_llvm_md_api *a, void *ll) {
    a->nmd_count = dlsym(ll, "LLVMGetNamedMetadataNumOperands"); a->nmd_ops = dlsym(ll, "LLVMGetNamedMetadataOperands");
    a->md_count = dlsym(ll, "LLVMGetMDNodeNumOperands"); a->md_ops = dlsym(ll, "LLVMGetMDNodeOperands");
    a->md_string = dlsym(ll, "LLVMGetMDString"); a->is_int = dlsym(ll, "LLVMIsAConstantInt"); a->int_value = dlsym(ll, "LLVMConstIntGetZExtValue");
    return a->nmd_count && a->nmd_ops && a->md_count && a->md_ops && a->md_string && a->is_int && a->int_value;
}
// The arguments of an OpenGL function as the AIR metadata lists them (the third operand of the air.vertex or air.fragment node): one dictionary per air.buffer, air.texture
// and air.sampler with @"type" (MTLArgumentType), @"index" (air.location_index), @"size" (air.buffer_size) and for textures @"textureType" and @"dataType", from air.arg_type_name.
// AppleMetalOpenGLRenderer binds only what the pipeline reflection lists (2026-11-21: without it no uniform buffer and no texture reached a draw).
static NSArray<NSDictionary *> *rn_gl_args(void *mod) {
    if (!rn_llvm_md_ok) return nil;
    const char *stage = rn_llvm_md.nmd_count(mod, "air.vertex") ? "air.vertex" : rn_llvm_md.nmd_count(mod, "air.fragment") ? "air.fragment" : NULL;
    if (!stage) return nil;
    void *fnode = NULL;
    rn_llvm_md.nmd_ops(mod, stage, &fnode);
    if (!fnode || rn_llvm_md.md_count(fnode) < 3) return nil;
    void *fops[3] = {0};
    rn_llvm_md.md_ops(fnode, fops);
    if (!fops[2]) return nil;
    const unsigned na = rn_llvm_md.md_count(fops[2]);
    void **aops = calloc(na ? na : 1, sizeof(void *));
    rn_llvm_md.md_ops(fops[2], aops);
    NSMutableArray<NSDictionary *> *out = [NSMutableArray array];
    for (unsigned a = 0; a < na; a++) {
        const unsigned no = aops[a] ? rn_llvm_md.md_count(aops[a]) : 0;
        if (!no || no > 64) continue;
        void *ops[64] = {0};
        rn_llvm_md.md_ops(aops[a], ops);
        int type = -1;
        unsigned long long index = 0, size = 0;
        NSString *tname = nil;
        for (unsigned o = 0; o < no; o++) {
            unsigned len = 0;
            const char *str = ops[o] ? rn_llvm_md.md_string(ops[o], &len) : NULL;
            if (!str) continue;
            NSString *k = [[NSString alloc] initWithBytes:str length:len encoding:NSUTF8StringEncoding];
            void *next = o + 1 < no ? ops[o + 1] : NULL;
            const BOOL nextInt = next && rn_llvm_md.is_int(next);
            if ([k isEqualToString:@"air.buffer"]) type = MTLArgumentTypeBuffer;
            else if ([k isEqualToString:@"air.texture"]) type = MTLArgumentTypeTexture;
            else if ([k isEqualToString:@"air.sampler"]) type = MTLArgumentTypeSampler;
            else if ([k isEqualToString:@"air.location_index"] && nextInt) index = rn_llvm_md.int_value(next);
            else if ([k isEqualToString:@"air.buffer_size"] && nextInt) size = rn_llvm_md.int_value(next);
            else if ([k isEqualToString:@"air.arg_type_name"] && next) { unsigned l2 = 0; const char *t = rn_llvm_md.md_string(next, &l2); if (t) tname = [[NSString alloc] initWithBytes:t length:l2 encoding:NSUTF8StringEncoding]; }
        }
        if (type < 0) continue;
        NSMutableDictionary *d = [@{@"type": @(type), @"index": @(index), @"size": @(size), @"gl": @YES} mutableCopy];
        if (type == MTLArgumentTypeTexture) {
            MTLTextureType tt = MTLTextureType2D;
            if ([tname hasPrefix:@"texture2d_array"]) tt = MTLTextureType2DArray;
            else if ([tname hasPrefix:@"texture2d_ms"]) tt = MTLTextureType2DMultisample;
            else if ([tname hasPrefix:@"texture1d_array"]) tt = MTLTextureType1DArray;
            else if ([tname hasPrefix:@"texture1d"]) tt = MTLTextureType1D;
            else if ([tname hasPrefix:@"texture3d"]) tt = MTLTextureType3D;
            else if ([tname hasPrefix:@"texturecube_array"]) tt = MTLTextureTypeCubeArray;
            else if ([tname hasPrefix:@"texturecube"]) tt = MTLTextureTypeCube;
            else if ([tname hasPrefix:@"texture_buffer"]) tt = MTLTextureTypeTextureBuffer;
            else if ([tname hasPrefix:@"depth2d_array"]) { tt = MTLTextureType2DArray; d[@"depth"] = @YES; }
            else if ([tname hasPrefix:@"depthcube"]) { tt = MTLTextureTypeCube; d[@"depth"] = @YES; }
            else if ([tname hasPrefix:@"depth2d"]) { d[@"depth"] = @YES; }
            MTLDataType dt = MTLDataTypeFloat;
            if ([tname containsString:@"<uint"]) dt = MTLDataTypeUInt;
            else if ([tname containsString:@"<int"]) dt = MTLDataTypeInt;
            else if ([tname containsString:@"<half"]) dt = MTLDataTypeHalf;
            d[@"textureType"] = @(tt);
            d[@"dataType"] = @(dt);
        }
        [out addObject:d];
    }
    free(aops);
    return out;
}

// The AIR bitcode of one of the base class's functions (bitcodeType 0), nil when it holds something else.
static NSData *rn_air_bitcode(id f) {
    if (![f respondsToSelector:@selector(bitcodeData)] || ![f respondsToSelector:@selector(bitcodeType)] ||
        ((NSUInteger (*)(id, SEL))objc_msgSend)(f, @selector(bitcodeType)) != 0) return nil;
    id bd = [f performSelector:@selector(bitcodeData)];
    NSData *bc = [bd isKindOfClass:[NSData class]] ? bd : nil;
    if (!bc && bd) { const void *p0; size_t len; dispatch_data_t m = dispatch_data_create_map((dispatch_data_t)bd, &p0, &len); bc = [NSData dataWithBytes:p0 length:len]; (void)m; }
    if (bc.length < 8) return nil;
    const uint32_t magic = *(const uint32_t *)bc.bytes;
    if (magic != 0x0B17C0DE && magic != 0xDEC04342) return nil;      // bitcode wrapper or raw bitcode ('BC' 0xC0DE)
    return bc;
}
#include "rn_visible_reflection.inc"

// A function of a library the base class made from Metal source (newLibraryWithSource:, which Chromium's Dawn and ANGLE use for every shader): an _MTLFunctionInternal whose
// bitcodeData (bitcodeType 0) is the AIR bitcode Apple's compiler service wrote (verified 2026-11-22: 0x0B17C0DE wrapper, like a metallib entry). It goes on as one of our own.
// Function constants given to the base class's newFunctionWithName:constantValues: are not carried over (not seen in use yet).
// Opt-in from 2026-11-22 to 2026-11-28, because Brave and the Claude app (Electron) hung the GPU queue with it. The hang was the bridge sending a frame's preamble and command stream as two
// jobs, so another process could run in between; with them sent as one job it did not come back in the runs made. On by default except in WindowServer (not tried there);
// /Users/Shared/rednavi-nosrclib or RN_METAL_NOSRCLIB turns it off; RN_METAL_SRCLIB turns it on for one process whatever the file says.
static RedNaviMTLFunction *rn_source_function(id f, id<MTLDevice> dev) {
    static int on = -1;
    if (on < 0) on = getenv("RN_METAL_SRCLIB") || (!rn_is_ws() && !getenv("RN_METAL_NOSRCLIB") && access("/Users/Shared/rednavi-nosrclib", F_OK) != 0);
    if (!on) return nil;
    NSData *bc = rn_air_bitcode(f);
    if (!bc) return nil;
    RedNaviMTLFunction *w = [RedNaviMTLFunction new];
    w->name = [(id<MTLFunction>)f name];
    w->type = [(id<MTLFunction>)f functionType];
    w->bitcode = bc;
    w->dev = dev;
    @synchronized ([RNRenderPass class]) {
        if (!g_srcnames) g_srcnames = [NSMutableSet new];
        if (w->name && ![g_srcnames containsObject:w->name]) {
            [g_srcnames addObject:w->name];
            NSUInteger nfc = [f respondsToSelector:@selector(functionConstantsDictionary)] ? [[f functionConstantsDictionary] count] : 0;
            rn_log("srclib: function %s (%s), bitcode %lu bytes, %lu function constants", w->name.UTF8String, w->type == MTLFunctionTypeKernel ? "kernel" : w->type == MTLFunctionTypeVertex ? "vertex" : w->type == MTLFunctionTypeVisible ? "visible" : "fragment", (unsigned long)bc.length, (unsigned long)nfc);
            if (getenv("RN_DUMP_SRCLIB")) {
                char p[PATH_MAX]; snprintf(p, sizeof p, "/tmp/rednavi-src-%s.bc", w->name.UTF8String);
                [bc writeToFile:@(p) atomically:NO];
            }
        }
    }
    return w;
}
static RedNaviMTLFunction *rn_gl_function(id f, id<MTLDevice> dev, NSString **why) {
    { RedNaviMTLFunction *s = rn_source_function(f, dev); if (s) return s; }
    static void *(*ctx_create)(void), (*ctx_dispose)(void *), (*mod_dispose)(void *);
    static int (*to_fd)(void *, int, int, int);
    static void *(*gen)(void *, const void *, uint32_t);
    static dispatch_once_t once;
    static os_unfair_lock lock = OS_UNFAIR_LOCK_INIT;
    static NSMutableDictionary<NSData *, NSArray *> *cache;     // request -> @[bitcode, arguments]
    dispatch_once(&once, ^{
        void *gl = dlopen("/System/Library/Frameworks/OpenGL.framework/Versions/A/Libraries/libGLVMPlugin.dylib", RTLD_NOW | RTLD_LOCAL);
        void *ll = dlopen("/System/Library/PrivateFrameworks/GPUCompiler.framework/Versions/A/Libraries/libLLVMContainer.dylib", RTLD_NOW | RTLD_LOCAL);
        if (gl && ll) {
            ctx_create = dlsym(ll, "LLVMContextCreate"); ctx_dispose = dlsym(ll, "LLVMContextDispose"); mod_dispose = dlsym(ll, "LLVMDisposeModule");
            to_fd = dlsym(ll, "LLVMWriteBitcodeToFD"); gen = dlsym(gl, "oglCodeGenServiceGenerateIR");
            rn_llvm_md_ok = rn_llvm_md_load(&rn_llvm_md, ll);
        }
        cache = [NSMutableDictionary new];
    });
    if (![f respondsToSelector:@selector(bitcodeData)] || ![f respondsToSelector:@selector(bitcodeType)] ||
        ((NSUInteger (*)(id, SEL))objc_msgSend)(f, @selector(bitcodeType)) != 1) { *why = [NSString stringWithFormat:@"the function is not from a RedNavi library (%s)", class_getName(object_getClass(f))]; return nil; }
    if (!ctx_create || !ctx_dispose || !mod_dispose || !to_fd || !gen) { *why = @"OpenGL function: libGLVMPlugin or libLLVMContainer is not usable"; return nil; }
    id bd = [f performSelector:@selector(bitcodeData)];
    NSData *req = [bd isKindOfClass:[NSData class]] ? bd : nil;
    if (!req && bd) { const void *p0; size_t len; dispatch_data_t m = dispatch_data_create_map((dispatch_data_t)bd, &p0, &len); req = [NSData dataWithBytes:p0 length:len]; (void)m; }
    if (req.length < 4) { *why = @"OpenGL function without a request"; return nil; }
    os_unfair_lock_lock(&lock);
    NSArray *hit = cache[req];
    os_unfair_lock_unlock(&lock);
    NSData *bc = hit[0];
    NSArray<NSDictionary *> *args = hit.count > 1 ? hit[1] : nil;
    if (!bc) {
        // Apple's library writes the bitcode to a file descriptor only. It goes through a pipe: a browser's GPU process runs in a sandbox that lets it make no file, and with a
        // temporary file every pipeline of Firefox failed (a white window).
        int fds[2];
        if (pipe(fds)) { *why = @"OpenGL function: no pipe"; return nil; }
        NSMutableData *out = [NSMutableData data];
        const int rfd = fds[0];
        dispatch_group_t reader = dispatch_group_create();
        dispatch_group_async(reader, dispatch_get_global_queue(QOS_CLASS_USER_INTERACTIVE, 0), ^{
            uint8_t part[16384];
            for (;;) {
                const ssize_t r = read(rfd, part, sizeof(part));
                if (r > 0) [out appendBytes:part length:(NSUInteger)r];
                else if (r == 0 || errno != EINTR) break;
            }
        });
        void *ctx = ctx_create();
        void *mod = gen(ctx, req.bytes, (uint32_t)req.length);
        const int werr = mod ? to_fd(mod, fds[1], 0, 0) : -1;
        close(fds[1]);                                       // the reader sees the end
        dispatch_group_wait(reader, DISPATCH_TIME_FOREVER);
        close(rfd);
        args = mod ? rn_gl_args(mod) : nil;
        if (mod) mod_dispose(mod);
        ctx_dispose(ctx);
        NSData *d = !werr && out.length ? out : nil;
        if (!d) { *why = [NSString stringWithFormat:@"OpenGL function: the GL code generator failed (request kind %u, %lu bytes)", *(const uint32_t *)req.bytes, (unsigned long)req.length]; return nil; }
        bc = d;
        os_unfair_lock_lock(&lock);
        cache[req] = args ? @[bc, args] : @[bc];
        os_unfair_lock_unlock(&lock);
        NSMutableString *al = [NSMutableString string];
        for (NSDictionary *a in args) [al appendFormat:@" %c%@%@", "b?ts"[[a[@"type"] intValue] & 3], a[@"index"], [a[@"size"] unsignedLongLongValue] ? [NSString stringWithFormat:@"(%@)", a[@"size"]] : @""];
        rn_log("OpenGL function: request kind %u, %lu bytes, AIR %lu bytes, arguments:%s", *(const uint32_t *)req.bytes, (unsigned long)req.length, (unsigned long)bc.length, args ? al.UTF8String : " (metadata not readable)");
        const char *dump = rn_diag ? getenv("RN_DUMP_AIR") : NULL;
        if (dump) {
            static int seq; [bc writeToFile:[NSString stringWithFormat:@"%s/gl_%02d_kind%u.air", dump, seq, *(const uint32_t *)req.bytes] atomically:NO];
            [req writeToFile:[NSString stringWithFormat:@"%s/gl_%02d_kind%u.req", dump, seq++, *(const uint32_t *)req.bytes] atomically:NO];
            Ivar fdv = class_getInstanceVariable(object_getClass(f), "_functionData");
            if (fdv) {                                       // MTLFunctionData: functionInputs at +112 and airScript at +152 (dispatch data)
                const char *base = (const char *)(__bridge void *)f + ivar_getOffset(fdv);
                const char *nm[2] = {"inputs", "airscript"}; const size_t off[2] = {112, 152};
                for (int k = 0; k < 2; k++) {
                    id o = (__bridge id)*(void * const *)(base + off[k]);
                    if (!o) { rn_log("GL function %s: nil", nm[k]); continue; }
                    const void *p0; size_t len; dispatch_data_t m = dispatch_data_create_map((dispatch_data_t)o, &p0, &len);
                    [[NSData dataWithBytes:p0 length:len] writeToFile:[NSString stringWithFormat:@"%s/gl_%02d_%s.bin", dump, seq - 1, nm[k]] atomically:NO];
                    rn_log("GL function %s: %lu bytes", nm[k], (unsigned long)len); (void)m;
                }
            }
            for (Class c = object_getClass(f); c && c != [NSObject class]; c = class_getSuperclass(c)) {
                unsigned ni = 0; Ivar *iv = class_copyIvarList(c, &ni);
                for (unsigned i = 0; i < ni; i++) {
                    const char *t = ivar_getTypeEncoding(iv[i]);
                    NSString *v = @"";
                    if (t && t[0] == '@') { id o = object_getIvar(f, iv[i]); v = o ? [[o description] substringToIndex:MIN((NSUInteger)300, [[o description] length])] : @"nil"; }
                    else if (t && (t[0] == 'Q' || t[0] == 'q' || t[0] == 'I' || t[0] == 'i')) v = [NSString stringWithFormat:@"%lld", (long long)*(int64_t *)((char *)(__bridge void *)f + ivar_getOffset(iv[i])) & (t[0] == 'I' || t[0] == 'i' ? 0xffffffffLL : -1LL)];
                    rn_log("GL function ivar %s.%s (%s): %s", class_getName(c), ivar_getName(iv[i]), t, v.UTF8String);
                }
                free(iv);
            }
        }
    }
    RedNaviMTLFunction *w = [RedNaviMTLFunction new];
    w->name = @"#main";
    w->type = [(id<MTLFunction>)f functionType];
    w->bitcode = bc;
    w->args = args;
    w->dev = dev;
    return w;
}
static id rn_render_pso_from_descriptor_body(id<MTLDevice> dev, MTLRenderPipelineDescriptor *desc, NSError **error) {
    if (error) *error = nil;
    NSString *why = nil;
    RedNaviMTLFunction *fn[2] = {(RedNaviMTLFunction *)desc.vertexFunction, (RedNaviMTLFunction *)desc.fragmentFunction};
    rn_vk *vk = rn_vk_shared();
    RedNaviMTLRenderPipelineState *p = [RedNaviMTLRenderPipelineState new];
    const uint64_t tStart = mach_absolute_time(); uint64_t tTranslated = 0;
    rn_log("render pipeline asked: vertex %s, fragment %s", fn[0] ? [fn[0].name UTF8String] : "-", fn[1] ? [fn[1].name UTF8String] : "-");
    if (!vk) why = @"RADV is not available";
    else if (fn[0] && !fn[1] && !desc.rasterizationEnabled) {
        // A vertex function with no fragment function and rasterization off (CoreSimulator's SimMetalHost makes these on every frame, 2026-11-28 log: 760 of them refused): no pixel is
        // produced, so the pipeline exists and its draws are skipped. A vertex function that stores to a buffer does not run; no such function has been seen.
        static unsigned said; if (said++ < 8) rn_log("render pipeline: vertex %s has no fragment function and rasterization is off: its draws are skipped", fn[0].name.UTF8String);
        p->names[0] = fn[0].name; p->discard = YES; p->dev = dev;
        return p;
    }
    else if (!fn[0]) why = @"a render pipeline needs a vertex function";
    else for (int s = 0; s < 2 && !why; s++) {
        if (!fn[s]) continue;                                // no fragment function with rasterization on: depth and stencil only, no colour is written (2026-12-02 log: 58 refused, SpringBoard's icon masks)
        if (![fn[s] isKindOfClass:[RedNaviMTLFunction class]] && !(fn[s] = rn_gl_function(fn[s], dev, &why))) break;
        if (fn[s]->type != (s ? MTLFunctionTypeFragment : MTLFunctionTypeVertex)) { why = @"the function has the wrong type for its stage"; break; }
        char err[300] = "";
        uint32_t *spv = NULL;
        size_t spvBytes = 0;
        rn_air_kernel_info info;
        memset(&info, 0, sizeof(info));
        rn_air_const fcc[rn_fc_room(fn[s]->fcs)];
        const unsigned nfc = rn_fc_array(fn[s]->fcs, fcc);
        if (getenv("RN_DUMP_SPV")) {                         // debugging: the specialized LLVM module next to the SPIR-V (the translator writes it where RN_AIR_DEBUG_LL says)
            static unsigned llSeq;
            setenv("RN_AIR_DEBUG_LL", [NSString stringWithFormat:@"%s/%02u_%s_%s.ll", getenv("RN_DUMP_SPV"), llSeq++, s ? "frag" : "vert", fn[s]->name.UTF8String].UTF8String, 1);
        }
        // A stage that calls visible functions (macOS 26 RenderBox: custom_effect_fragment and primitive_custom_fragment, which draw icons and the translucent materials) refers to
        // them by @<name>.MTL_VISIBLE_FN_REF declarations; the functions the pipeline links (MTLLinkedFunctions) are linked into the stage's module before it is translated.
        NSData *stageBitcode = fn[s]->bitcode;
        if (memmem(stageBitcode.bytes, stageBitcode.length, ".MTL_VISIBLE_FN_REF", 19)) {
            MTLLinkedFunctions *lf = s ? desc.fragmentLinkedFunctions : desc.vertexLinkedFunctions;
            NSMutableArray *all = [NSMutableArray array];
            if (lf.functions) [all addObjectsFromArray:lf.functions];
            if (lf.privateFunctions) [all addObjectsFromArray:lf.privateFunctions];
            for (NSUInteger i = 0; i < all.count; i++) {
                if ([all[i] isKindOfClass:[RedNaviMTLFunction class]]) continue;
                RedNaviMTLFunction *src = rn_source_function(all[i], dev);
                if (src) all[i] = src;
            }
            static int said; if (said++ < 6) rn_log("render pipeline: %s function %s calls visible functions; linked %lu, private %lu, binary %lu, groups %lu, preloaded libraries %lu", s ? "fragment" : "vertex", fn[s]->name.UTF8String, (unsigned long)lf.functions.count, (unsigned long)lf.privateFunctions.count, (unsigned long)lf.binaryFunctions.count, (unsigned long)lf.groups.count, (unsigned long)(s ? desc.fragmentPreloadedLibraries.count : desc.vertexPreloadedLibraries.count));
            if (all.count) {
                { static int said2; if (said2++ < 6) { NSMutableString *nm = [NSMutableString string]; for (id lfn in all) [nm appendFormat:@" %@(%@)", [(id)lfn name], NSStringFromClass([lfn class])]; rn_log("render pipeline: linked function names:%s", nm.UTF8String); } }
                [all addObjectsFromArray:rn_static_deps(all, NO)];
                NSMutableData *fnStore = [NSMutableData dataWithLength:sizeof(rn_air_stitch_fn) * all.count];
                rn_air_stitch_fn *fns = fnStore.mutableBytes;
                unsigned nf = 0;
                for (RedNaviMTLFunction *lfn in all) {
                    if (![lfn isKindOfClass:[RedNaviMTLFunction class]]) { why = [NSString stringWithFormat:@"linked function %@ is not from a RedNavi library", [(id)lfn name]]; break; }
                    fns[nf++] = (rn_air_stitch_fn){lfn.name.UTF8String, lfn->bitcode.bytes, lfn->bitcode.length};
                }
                {   // debugging: the stage and the functions it links, for a harness (touch /Users/Shared/rednavi-dumplink)
                    static int dumped; struct stat dst;
                    if (dumped < 6 && stat("/Users/Shared/rednavi-dumplink", &dst) == 0) {
                        dumped++; mkdir("/private/var/tmp/rn-link", 0777);
                        [stageBitcode writeToFile:[NSString stringWithFormat:@"/private/var/tmp/rn-link/stage_%s.bc", fn[s]->name.UTF8String] atomically:NO];
                        for (unsigned q = 0; q < nf; q++) [[NSData dataWithBytes:fns[q].bitcode length:fns[q].bytes] writeToFile:[NSString stringWithFormat:@"/private/var/tmp/rn-link/%s_fn%u_%s.bc", fn[s]->name.UTF8String, q, fns[q].name] atomically:NO];
                        chmod("/private/var/tmp/rn-link", 0777);
                    }
                }
                char *text = NULL, lerr[400] = ""; size_t tb = 0;
                if (!why && rn_air_link_visible(NULL, stageBitcode.bytes, stageBitcode.length, fns, nf, &text, &tb, lerr, sizeof(lerr))) why = [NSString stringWithFormat:@"%s function %s: linking its functions: %s", s ? "fragment" : "vertex", fn[s]->name.UTF8String, lerr];
                if (why) break;
                stageBitcode = [NSData dataWithBytes:text length:tb];
                rn_air_stitch_free(text);
            }
        }
        NSArray *memo = nil;
        // A fragment function is translated for the pipeline's raster sample count (air.get_num_samples, which ANGLE's WebGL shaders read), in bits 8 and up of the stage word,
        // so the memo and the disk cache keep one module per count. Without it the translator assumes one sample.
        const unsigned rsc = desc.rasterSampleCount > 1 ? (unsigned)desc.rasterSampleCount : 1;
        const int stageWord = s ? (RN_AIR_FRAGMENT | (rsc > 1 && rn_air_raster_samples_supported() ? (int)(rsc << 8) : 0)) : RN_AIR_VERTEX;
        if (!getenv("RN_DUMP_SPV") && access("/Users/Shared/rednavi-finederiv", F_OK) != 0) {
            memo = rn_translate_memo(stageWord, stageBitcode, fn[s]->name.UTF8String, fcc, nfc, err, sizeof(err));
            if (memo) { spv = (uint32_t *)[(NSData *)memo[1] bytes]; spvBytes = [(NSData *)memo[1] length]; memcpy(&info, [(NSData *)memo[2] bytes], sizeof(info)); }
        }
        if (!memo && rn_air_translate_stage_fc(NULL, stageWord, stageBitcode.bytes, stageBitcode.length, fn[s]->name.UTF8String, fcc, nfc, &info, &spv, &spvBytes, err, sizeof(err))) {
            why = [NSString stringWithFormat:@"%s function %s: %s", s ? "fragment" : "vertex", fn[s]->name.UTF8String, err];
            if (strstr(err, "visible function") && access("/Users/Shared/rednavi-dumplink", F_OK) == 0) {   // debugging: the stage that fails
                static int failDumped; if (!failDumped++) { mkdir("/private/var/tmp/rn-link", 0777); chmod("/private/var/tmp/rn-link", 0777); [stageBitcode writeToFile:[NSString stringWithFormat:@"/private/var/tmp/rn-link/fail_%s.bc", fn[s]->name.UTF8String] atomically:NO]; }
            }
            break;
        }
        p->names[s] = fn[s]->name;
        if (s && access("/Users/Shared/rednavi-finederiv", F_OK) == 0) {   // experiment: the derivatives of a fragment stage are asked for in the fine variant (the plain ones leave the choice to the GPU, which may give one value per 2x2 quad)
            uint32_t *w = (uint32_t *)spv; const size_t nw = spvBytes / 4;
            for (size_t i = 5; i < nw;) {
                const uint32_t op = w[i] & 0xffff, wc = w[i] >> 16;
                if (!wc || i + wc > nw) break;
                if (op >= 207 && op <= 209) w[i] = (w[i] & 0xffff0000u) | (op + 3);   // OpDPdx, OpDPdy, OpFwidth -> the Fine ones
                i += wc;
            }
        }
        p->spv[s] = [NSData dataWithBytes:spv length:spvBytes];
        { uint32_t h = 2166136261u; for (size_t b = 0; b < spvBytes; b++) h = (h ^ ((const uint8_t *)spv)[b]) * 16777619u; p->spvHash[s] = h; }
        if (getenv("RN_SPV_OVERRIDE_DIR") || getenv("RN_DUMP_SPV")) {              // debugging: a module is known by the FNV-1a hash of its SPIR-V; a file <hash>.spv in the override directory replaces it
            uint32_t h = 2166136261u; for (size_t b = 0; b < spvBytes; b++) h = (h ^ ((const uint8_t *)spv)[b]) * 16777619u;
            if (getenv("RN_DUMP_SPV")) rn_log("spv hash %08x: %s %s (%lu bytes)", h, s ? "fragment" : "vertex", fn[s]->name.UTF8String, (unsigned long)spvBytes);
            if (getenv("RN_SPV_OVERRIDE_DIR")) {
                NSData *o = [NSData dataWithContentsOfFile:[NSString stringWithFormat:@"%s/%08x.spv", getenv("RN_SPV_OVERRIDE_DIR"), h]];
                if (o) { p->spv[s] = o; rn_log("spv hash %08x replaced by the override file (%lu bytes)", h, (unsigned long)o.length); }
            }
        }
        if (getenv("RN_DUMP_SPV")) {                         // debugging: the SPIR-V of every translated stage, to read with spirv-dis
            static unsigned spvSeq;
            NSString *f = [NSString stringWithFormat:@"%s/%02u_%s_%s.spv", getenv("RN_DUMP_SPV"), spvSeq++, s ? "frag" : "vert", fn[s]->name.UTF8String];
            [p->spv[s] writeToFile:f atomically:NO];
        }
        if (!memo) rn_air_free(spv, spvBytes);
        unsigned n = info.binding_count < RN_VK_MAX_BINDINGS ? info.binding_count : RN_VK_MAX_BINDINGS;
        p->n[s] = n;
        {
            NSMutableString *vs = [NSMutableString stringWithFormat:@"fc%u", nfc];
            for (unsigned c = 0; c < nfc; c++) {
                if (fcc[c].index >= 0) [vs appendFormat:@" %d=", fcc[c].index]; else [vs appendFormat:@" %s=", fcc[c].name];
                for (uint32_t b = 0; b < fcc[c].size && b < 8; b++) [vs appendFormat:@"%02x", ((const uint8_t *)fcc[c].data)[b]];
            }
            unsigned nk[8] = {0};
            for (unsigned b = 0; b < n; b++) if (info.bindings[b].kind < 8) nk[info.bindings[b].kind]++;
            [vs appendFormat:@" | buf%u tex%u stor%u smp%u static%u null%u in%u", nk[0], nk[1], nk[2], nk[3], nk[4], nk[5], nk[6]];
            for (unsigned b = 0; b < n; b++) {   // the constexpr samplers of the shader: index, filters (min/mag/mip), address modes, unnormalized coordinates
                const rn_air_binding *sb = &info.bindings[b];
                if (sb->kind == RN_AIR_STATIC_SAMPLER) [vs appendFormat:@" ss%u=f%u%u%u,a%u%u%u,px%u", sb->metal_index, sb->min_filter, sb->mag_filter, sb->mip_filter, sb->address[0], sb->address[1], sb->address[2], sb->pixel_coords];
            }
            p->variant[s] = vs;
        }
        for (unsigned i = 0; i < n; i++) {
            const rn_air_binding *ab = &info.bindings[i];
            p->binds[s][i] = (rn_vk_binding){ab->binding, ab->writable, ab->kind == RN_AIR_NULL_TEXTURE ? RN_VK_SAMPLED_IMAGE : ab->kind, NULL, ab->array_element, ab->array_count};
            p->kind[s][i] = (ab->kind == RN_AIR_NULL_TEXTURE ? RN_AIR_NULL_TEXTURE : ab->kind) | (ab->dim << 8);   // the dimension of a texture rides in the upper bits (a placeholder needs it)
            p->mi[s][i] = ab->metal_index;
            if (ab->kind == RN_AIR_STATIC_SAMPLER) {
                p->sampl[s][i] = (rn_vk_sampler_desc){ab->min_filter, ab->mag_filter, ab->mip_filter, {ab->address[0], ab->address[1], ab->address[2]}, 0, ab->border, ab->lod_min, ab->lod_max};
                p->binds[s][i].sampler = &p->sampl[s][i];
            }
        }
        if (fn[s]->args) p->args[s] = fn[s]->args;
        else {                                               // a function of a Metal library: the reflection from the translator's bindings (no buffer sizes)
            static const MTLTextureType tt[8][2] = {{MTLTextureType1D, MTLTextureType1DArray}, {MTLTextureType2D, MTLTextureType2DArray}, {MTLTextureType3D, MTLTextureType3D},
                                                    {MTLTextureTypeCube, MTLTextureTypeCubeArray}, {MTLTextureTypeTextureBuffer, MTLTextureTypeTextureBuffer}};
            NSMutableArray<NSDictionary *> *a = [NSMutableArray array];
            for (unsigned i = 0; i < n; i++) {
                const rn_air_binding *ab = &info.bindings[i];
                if (ab->kind == RN_AIR_BUFFER) [a addObject:@{@"type": @(MTLArgumentTypeBuffer), @"index": @(ab->metal_index), @"size": @0, @"writable": @(ab->writable)}];
                else if (ab->kind == RN_AIR_SAMPLER) [a addObject:@{@"type": @(MTLArgumentTypeSampler), @"index": @(ab->metal_index)}];
                else if (ab->kind == RN_AIR_TEXTURE || ab->kind == RN_AIR_STORAGE_IMAGE || ab->kind == RN_AIR_NULL_TEXTURE)
                    [a addObject:@{@"type": @(MTLArgumentTypeTexture), @"index": @(ab->metal_index), @"textureType": @((ab->dim & RN_AIR_DIM_MS) ? ((ab->dim & 8) ? MTLTextureType2DMultisampleArray : MTLTextureType2DMultisample) : tt[ab->dim & 7][(ab->dim >> 3) & 1]), @"dataType": @(MTLDataTypeFloat), @"writable": @(ab->kind == RN_AIR_STORAGE_IMAGE)}];
            }
            p->args[s] = a;
        }
    }
    if (!why && p->spv[0] && p->spv[1]) p->spv[1] = rn_spv_match_varyings(p->spv[0], p->spv[1]);
    if (!why) {
        for (NSUInteger i = 0; i < 8; i++) {
            const MTLPixelFormat pf = desc.colorAttachments[i].pixelFormat;
            if (pf == MTLPixelFormatInvalid) continue;
            const int f = rn_vk_format_of(pf);
            if (!f) { why = [NSString stringWithFormat:@"colour attachment %lu: pixel format %lu is not supported", (unsigned long)i, (unsigned long)pf]; break; }
            if (i != p->nt) { why = @"colour attachments must be contiguous from 0"; break; }
            MTLRenderPipelineColorAttachmentDescriptor *ca = desc.colorAttachments[i];
            rn_vk_blend *bl = &p->blend[p->nt];
            bl->write_mask = rn_vk_write_mask(ca.writeMask);
            if (ca.blendingEnabled) {
                bl->enabled = 1;
                if (!rn_vk_blend_factor(ca.sourceRGBBlendFactor, &bl->src_rgb) || !rn_vk_blend_factor(ca.destinationRGBBlendFactor, &bl->dst_rgb) ||
                    !rn_vk_blend_factor(ca.sourceAlphaBlendFactor, &bl->src_a) || !rn_vk_blend_factor(ca.destinationAlphaBlendFactor, &bl->dst_a) ||
                    !rn_vk_blend_op(ca.rgbBlendOperation, &bl->op_rgb) || !rn_vk_blend_op(ca.alphaBlendOperation, &bl->op_a)) { why = @"a blend factor or operation is not supported"; break; }
            } else {
                bl->src_rgb = bl->src_a = 1;                       // Vulkan wants valid values even when blending is off
            }
            p->tfmt[p->nt++] = f;
        }
        // The vertex descriptor of [[stage_in]] vertex functions: layouts[i] is vertex buffer index i, attribute n is the shader's [[attribute(n)]].
        MTLVertexDescriptor *vd = desc.vertexDescriptor;
        uint8_t intype[16] = {0};
        if (vd) rn_spv_input_types(p->spv[0], intype);
        for (NSUInteger i = 0; vd && !why && i < 16; i++) {
            MTLVertexAttributeDescriptor *a = vd.attributes[i];
            if (a.format == MTLVertexFormatInvalid) continue;
            const unsigned vf = intype[i] ? rn_vk_vertex_format_int(rn_vk_vertex_format(a.format)) : rn_vk_vertex_format(a.format);
            if (!vf) { why = [NSString stringWithFormat:@"vertex attribute %lu: format %lu is not supported", (unsigned long)i, (unsigned long)a.format]; break; }
            if (a.bufferIndex >= RN_MTL_SLOTS) { why = @"a vertex buffer index is 31 or more"; break; }
            p->vattr[p->nvattr++] = (rn_vk_vattr){(unsigned)i, (unsigned)a.bufferIndex, vf, (unsigned)a.offset};
        }
        for (NSUInteger i = 0; vd && !why && i < RN_MTL_SLOTS; i++) {
            MTLVertexBufferLayoutDescriptor *l = vd.layouts[i];
            BOOL used = NO;
            for (unsigned k = 0; k < p->nvattr; k++) if (p->vattr[k].binding == i) used = YES;
            if (!used) continue;
            // Constant: every vertex reads the first element (OpenGL's current value of an attribute array that is not enabled), which is a per-vertex binding with stride 0 in Vulkan.
            const BOOL constant = l.stepFunction == MTLVertexStepFunctionConstant;
            if (l.stepFunction != MTLVertexStepFunctionPerVertex && l.stepFunction != MTLVertexStepFunctionPerInstance && !constant) { why = @"this vertex step function is not supported"; break; }
            if (l.stepFunction == MTLVertexStepFunctionPerInstance && l.stepRate != 1) { why = @"a vertex step rate other than 1 is not supported"; break; }
            if (l.stride == 0 && !constant) { why = @"a vertex buffer layout with stride 0 is not supported"; break; }
            p->vlayout[p->nvlayout++] = (rn_vk_vlayout){(unsigned)i, constant ? 0u : (unsigned)l.stride, l.stepFunction == MTLVertexStepFunctionPerInstance};
        }
        p->dfmt = rn_depth_format_of(desc.depthAttachmentPixelFormat) ?: rn_depth_format_of(desc.stencilAttachmentPixelFormat);
        // Private: AppleMetalOpenGLRenderer sets it on its pipelines and leaves OpenGL's clip space in the shaders. Without it every primitive with a negative z was clipped (Firefox's
        // WebRender puts all but the first there: the window showed the cleared tiles only, 2026-12-24).
        SEL oglSel = sel_registerName("openGLModeEnabled");
        p->openglClip = [desc respondsToSelector:oglSel] && ((BOOL (*)(id, SEL))objc_msgSend)(desc, oglSel);
        if (p->openglClip) { static int saidOgl; if (saidOgl++ < 4) rn_log("render pipeline: openGLModeEnabled=1 (using [-w, w] depth clip)"); }
        if (!p->nt && p->dfmt) {                                   // a pass with only depth: one colour target that nothing is written to (the pass supplies a scratch image of the depth's size)
            p->tfmt[0] = RN_VK_RGBA8; p->blend[0] = (rn_vk_blend){.src_rgb = 1, .src_a = 1, .write_mask = 0}; p->nt = 1;
        }
        if (!why && !p->nt) why = @"a render pipeline needs a colour attachment";
        p->samples = desc.rasterSampleCount > 1 ? (unsigned)desc.rasterSampleCount : 1;
        if (!why && p->samples > 1 && !(rn_vk_sample_counts(rn_vk_shared()) & p->samples)) why = [NSString stringWithFormat:@"rasterSampleCount %u is not supported", p->samples];
        tTranslated = mach_absolute_time();
        if (!why && ![p renderForPrimitive:3 cull:0 clockwise:YES]) why = @"RADV refused the pipeline";
    }
    if (why) {
        rn_log("render pipeline failed: %s", why.UTF8String);
        if (error) *error = [NSError errorWithDomain:MTLLibraryErrorDomain code:MTLLibraryErrorInternal userInfo:@{NSLocalizedDescriptionKey: why}];
        return nil;
    }
    p->dev = dev;
    { static mach_timebase_info_data_t tb; if (!tb.denom) mach_timebase_info(&tb); const uint64_t tEnd = mach_absolute_time();
      rn_log("render pipeline time: %.1f ms before RADV (translation, bindings), %.1f ms in RADV", (double)(tTranslated - tStart) * tb.numer / tb.denom / 1e6, (double)(tEnd - tTranslated) * tb.numer / tb.denom / 1e6);
      if ((double)(tTranslated - tStart) * tb.numer / tb.denom / 1e6 > 100) rn_log("render pipeline slow: %s / %s : fragment %s", p->names[0].UTF8String ?: "-", p->names[1].UTF8String ?: "-", p->variant[1].UTF8String ?: "-"); }
    rn_log("render pipeline %p made: vertex %lu bytes of SPIR-V (%u bindings), fragment %lu (%u bindings), %u vertex attributes", p, (unsigned long)p->spv[0].length, p->n[0], (unsigned long)p->spv[1].length, p->n[1], p->nvattr);
    return p;
}

// Test hook for tools/mtl_library_test.m: a library from data without a device.
id rn_test_library(NSData *blob, NSError **error) { return [[RedNaviMTLLibrary alloc] initWithDevice:nil data:blob error:error]; }

// ---------------------------------------------------------------------------------------------------------------------------------------- installation on the device class

typedef uintptr_t (*rn_imp_len_opt)(id, SEL, NSUInteger, NSUInteger);
typedef uintptr_t (*imp_fn_err1)(id, SEL, id);
typedef uintptr_t (*rn_imp_bytes)(id, SEL, const void *, NSUInteger, NSUInteger);

// The bytes a texture takes in a heap (heapTextureSizeAndAlignWithDescriptor: of the device and the heap's own count): texel size x texels of every level and slice, a third more
// for the mip chain, rounded up to 4 KB. The base class would answer from the tables of a vendor driver, which this device does not have.
static MTLSizeAndAlign rn_heap_texture_size(MTLTextureDescriptor *desc) {
    unsigned texel = rn_vk_format_texel_bytes(rn_vk_format_of(desc.pixelFormat));
    if (!texel) texel = 16;
    NSUInteger slices = MAX(desc.arrayLength, 1) * (desc.textureType == MTLTextureTypeCube || desc.textureType == MTLTextureTypeCubeArray ? 6 : 1);
    NSUInteger bytes = (NSUInteger)texel * MAX(desc.width, 1) * MAX(desc.height, 1) * MAX(desc.depth, 1) * slices;
    if (desc.mipmapLevelCount > 1) bytes += bytes / 3;
    return (MTLSizeAndAlign){(bytes + 4095) & ~(NSUInteger)4095, 4096};
}

// Heaps (newHeapWithDescriptor:): no sub-allocation yet. A resource made from a heap is a resource of the device, allocated on its own; the heap counts the bytes of the resources
// made from it that are still alive (a lease object rides on each resource and gives its bytes back when the resource goes away), so that size, usedSize and the refusal of an
// allocation that does not fit behave as a heap's do. heapOffset stays 0, and placement heaps (resources at an offset the app chooses) are not supported.
@class RedNaviMTLHeap;
@interface RNHeapLease : NSObject { @public RedNaviMTLHeap *__weak heap; NSUInteger bytes; }
@end
struct rn_range { NSUInteger off, len; const void *owner; };
@interface RedNaviMTLHeap : NSObject <MTLHeap> {
@public
    id<MTLDevice> dev_;
    MTLHeapDescriptor *desc_;
    _Atomic NSUInteger used_;
    NSString *label_;
    RNBacking *mem_;                                 // the heap's memory (nil when it could not be allocated: then each buffer gets its own, as before)
    // The taken ranges of mem_, sorted by offset: one for each buffer that is alive and not aliasable (a C array: Geekbench keeps more than 30000 buffers in one heap, and building and
    // sorting a list of objects for each new buffer took most of the CPU time there). The first packed_ ranges touch each other from offset 0, so the search starts after them.
    struct rn_range *ranges_; size_t nranges_, cranges_, packed_;
}
- (instancetype)initWithDevice:(id<MTLDevice>)d descriptor:(MTLHeapDescriptor *)desc;
@end
@implementation RNHeapLease
- (void)dealloc { RedNaviMTLHeap *h = heap; if (h) atomic_fetch_sub(&h->used_, bytes); }
@end
static char rn_heap_lease_key;
@implementation RedNaviMTLHeap
+ (void)load { class_addProtocol(self, @protocol(MTLHeap)); }
- (instancetype)initWithDevice:(id<MTLDevice>)d descriptor:(MTLHeapDescriptor *)desc {
    if (!(self = [super init])) return nil;
    dev_ = d;
    desc_ = [desc copy];
    rn_vk *vk = rn_vk_shared();
    // A Private heap's memory is one allocation in VRAM the CPU cannot map (its buffers are Private too); a Shared or Managed heap's is host memory within the per-process budget.
    // When neither works the heap has no memory of its own and each resource gets its own (counted against the heap's size).
    const char *where = "none";
    if (vk && desc.size && desc.storageMode == MTLStorageModePrivate && !rn_is_ws()) {
        mem_ = [RNBacking new];
        mem_->b = rn_vk_buffer_create_device(vk, desc.size);
        if (mem_->b) { mem_->host = NO; where = "VRAM"; } else mem_ = nil;
    }
    if (!mem_ && vk && desc.size && rn_buf_budget_take(desc.size)) {
        mem_ = [RNBacking new];
        mem_->b = rn_vk_buffer_create(vk, desc.size);
        if (mem_->b) { mem_->host = YES; where = "host memory"; atomic_fetch_add(&g_proc_buf_bytes, (long)rn_vk_buffer_length(mem_->b) - (long)desc.size); }   // charged at its real length
        else { mem_ = nil; rn_buf_budget_give(desc.size); }
    }
    if (mem_) { atomic_fetch_add(&g_hb_live, 1); atomic_fetch_add(&g_hb_bytes, (long)rn_vk_buffer_length(mem_->b)); }
    rn_log("heap: %lu bytes, storage %lu, type %ld, memory in %s", (unsigned long)desc.size, (unsigned long)desc.storageMode, (long)desc.type, where);
    return self;
}
// Takes the bytes from the heap if they fit; NO when they do not.
- (BOOL)reserve:(NSUInteger)need {
    NSUInteger cur = atomic_load(&used_);
    do { if (cur + need > desc_.size) return NO; } while (!atomic_compare_exchange_weak(&used_, &cur, cur + need));
    return YES;
}
- (void)lease:(id)resource bytes:(NSUInteger)need {
    if (!resource) { atomic_fetch_sub(&used_, need); return; }
    RNHeapLease *l = [RNHeapLease new];
    l->heap = self; l->bytes = need;
    objc_setAssociatedObject(resource, &rn_heap_lease_key, l, OBJC_ASSOCIATION_RETAIN);
}
- (id<MTLDevice>)device { return dev_; }
- (NSString *)label { return label_; }
- (void)setLabel:(NSString *)label { label_ = [label copy]; }
- (MTLStorageMode)storageMode { return desc_.storageMode; }
- (MTLCPUCacheMode)cpuCacheMode { return desc_.cpuCacheMode; }
- (MTLHazardTrackingMode)hazardTrackingMode { return desc_.hazardTrackingMode; }
- (MTLResourceOptions)resourceOptions { return desc_.resourceOptions; }
- (MTLPurgeableState)setPurgeableState:(MTLPurgeableState)state { return MTLPurgeableStateNonVolatile; }
- (MTLHeapType)type { return desc_.type; }
- (NSUInteger)size { return desc_.size; }
- (NSUInteger)usedSize { return atomic_load(&used_); }
- (NSUInteger)currentAllocatedSize { return desc_.size; }
- (NSUInteger)allocatedSize { return desc_.size; }
- (NSUInteger)maxAvailableSizeWithAlignment:(NSUInteger)alignment {
    NSUInteger a = alignment > 1 ? alignment : 1;
    NSUInteger start = (atomic_load(&used_) + a - 1) / a * a;
    return start < desc_.size ? desc_.size - start : 0;
}
- (void)rn_aliased:(RedNaviMTLBuffer *)x {
    atomic_fetch_add(&g_hb_alias, 1);
    RNHeapLease *l = objc_getAssociatedObject(x, &rn_heap_lease_key);
    if (l && l->bytes) { atomic_fetch_sub(&used_, l->bytes); l->bytes = 0; }
}
// The lowest offset where `need` bytes (a multiple of 256, like every range) fit between the taken ranges, and in *index the place of the new range in the list; NSNotFound when none.
- (NSUInteger)placeBytes:(NSUInteger)need index:(size_t *)index {
    size_t i = packed_;
    NSUInteger at = i ? ranges_[i - 1].off + ranges_[i - 1].len : 0;
    for (; i < nranges_ && at + need > ranges_[i].off; i++) at = ranges_[i].off + ranges_[i].len;
    *index = i;
    return at + need <= rn_vk_buffer_length(mem_->b) ? at : NSNotFound;
}
- (BOOL)take:(NSUInteger)need at:(NSUInteger)at index:(size_t)i owner:(const void *)owner {
    if (nranges_ == cranges_) {
        const size_t c = cranges_ ? cranges_ * 2 : 64;
        struct rn_range *r = realloc(ranges_, c * sizeof(*r));
        if (!r) return NO;
        ranges_ = r; cranges_ = c;
    }
    memmove(ranges_ + i + 1, ranges_ + i, (nranges_ - i) * sizeof(*ranges_));
    ranges_[i] = (struct rn_range){at, need, owner};
    nranges_++;
    while (packed_ < nranges_ && ranges_[packed_].off == (packed_ ? ranges_[packed_ - 1].off + ranges_[packed_ - 1].len : 0)) packed_++;
    return YES;
}
// A buffer died or was made aliasable: its range is free again.
- (void)rn_unplace:(const void *)buffer at:(NSUInteger)offset {
    @synchronized(self) {
        size_t lo = 0, hi = nranges_;
        while (lo < hi) { const size_t m = (lo + hi) / 2; if (ranges_[m].off < offset) lo = m + 1; else hi = m; }
        if (lo >= nranges_ || ranges_[lo].off != offset || ranges_[lo].owner != buffer) return;
        memmove(ranges_ + lo, ranges_ + lo + 1, (nranges_ - lo - 1) * sizeof(*ranges_));
        nranges_--;
        if (lo < packed_) packed_ = lo;
    }
}
- (void)dealloc { free(ranges_); }
- (id<MTLBuffer>)newBufferWithLength:(NSUInteger)length options:(MTLResourceOptions)options {
    NSUInteger need = (length + 255) & ~(NSUInteger)255;
    if (!need) need = 256;
    if (![self reserve:need]) return nil;
    if (!mem_) {                                     // no memory of its own: a buffer of the device, counted against the heap
        id<MTLBuffer> x = [dev_ newBufferWithLength:length options:options];
        [self lease:x bytes:need];
        return x;
    }
    RedNaviMTLBuffer *x = nil;
    @synchronized(self) {
        size_t index = 0;
        const NSUInteger at = [self placeBytes:need index:&index];
        rn_vk_buffer *sub = at == NSNotFound ? NULL : rn_vk_buffer_create_in(rn_vk_shared(), mem_->b, at, need);
        if (sub) {
            x = [[RedNaviMTLBuffer alloc] initWithDevice:dev_ backing:mem_ buffer:sub length:length options:options heap:self];
            x->heapOffset_ = at;
            if ([self take:need at:at index:index owner:(__bridge void *)x]) x->placed_ = YES;
            else x = nil;
        }
    }
    if (!x) { atomic_fetch_sub(&used_, need); atomic_fetch_add(&g_hb_reuse, 1); return nil; }   // fragmented: the caller makes another heap
    atomic_fetch_add(&g_hb_new, 1);
    [self lease:x bytes:need];
    return x;
}
- (id<MTLTexture>)newTextureWithDescriptor:(MTLTextureDescriptor *)desc {
    NSUInteger need = rn_heap_texture_size(desc).size;
    if (![self reserve:need]) return nil;
    id<MTLTexture> t = [dev_ newTextureWithDescriptor:desc];
    [self lease:t bytes:need];
    return t;
}
// Placement heaps: the app picks the offset, and resources over the same bytes alias on purpose (MPSGraph puts its temporary tensors there). A buffer is bound at that offset
// of the heap's memory. A texture is not (textures here are images with a host copy of their own): it gets its own memory, so it does not share bytes with what overlaps it.
- (id<MTLBuffer>)newBufferWithLength:(NSUInteger)length options:(MTLResourceOptions)options offset:(NSUInteger)offset {
    const NSUInteger need = length ? length : 1;
    if (desc_.type != MTLHeapTypePlacement || offset + need > desc_.size) {
        static int said; if (said++ < 20) rn_log("heap: buffer of %lu bytes at offset %lu of a heap of %lu bytes (type %ld): not placeable, nil", (unsigned long)length, (unsigned long)offset, (unsigned long)desc_.size, (long)desc_.type);
        return nil;
    }
    RedNaviMTLBuffer *x = nil;
    rn_vk_buffer *sub = mem_ ? rn_vk_buffer_create_in(rn_vk_shared(), mem_->b, offset, need) : NULL;
    if (sub) { x = [[RedNaviMTLBuffer alloc] initWithDevice:dev_ backing:mem_ buffer:sub length:length options:options heap:self]; x->heapOffset_ = offset; }
    else {
        static int said; if (said++ < 20) rn_log("heap: buffer of %lu bytes at offset %lu: %s, a buffer of its own", (unsigned long)length, (unsigned long)offset, mem_ ? "the offset is not aligned for the card" : "the heap has no memory");
        x = [dev_ newBufferWithLength:length options:options];
    }
    if (!x) { static int said; if (said++ < 20) rn_log("heap: buffer of %lu bytes at offset %lu: allocation failed, nil", (unsigned long)length, (unsigned long)offset); return nil; }
    NSUInteger cur = atomic_load(&used_);                // usedSize: the highest end placed so far
    while (offset + need > cur && !atomic_compare_exchange_weak(&used_, &cur, offset + need)) {}
    return x;
}
- (id<MTLTexture>)newTextureWithDescriptor:(MTLTextureDescriptor *)desc offset:(NSUInteger)offset {
    if (desc_.type != MTLHeapTypePlacement) { static int said; if (said++ < 20) rn_log("heap: texture at offset %lu of a heap that is not a placement heap, nil", (unsigned long)offset); return nil; }
    static int said; if (said++ < 20) rn_log("heap: texture %lux%lu format %lu at offset %lu of a placement heap: memory of its own (not aliased)", (unsigned long)desc.width, (unsigned long)desc.height, (unsigned long)desc.pixelFormat, (unsigned long)offset);
    id<MTLTexture> t = [dev_ newTextureWithDescriptor:desc];
    if (!t) rn_log("heap: texture at offset %lu: allocation failed, nil", (unsigned long)offset);
    return t;
}
@end
#include "rn_mtl3_io.inc"
#include "rn_mtl3_residency.inc"
#include "rn_mtl3_functable.inc"
#include "rn_mtl3_argbuf.inc"
#include "rn_mtl3_icb.inc"

void rn_compute_install(Class k, Class sup) {
    if (!rn_is_ws()) rn_install_argument_encoder_hooks();
    rn_install_icb(k);
    rn_install_visible_reflection(k);
    {
        const char *classes[] = {"RedNaviMTLBuffer", "RedNaviMTLTexture", "RedNaviMTLSamplerState", "RedNaviMTLComputePipelineState", "RedNaviMTLRenderPipelineState", "RedNaviMTLComputeCommandEncoder",
                                 "RedNaviMTLRenderCommandEncoder", "RedNaviMTLBlitCommandEncoder", "RedNaviMTLCommandBuffer", "RedNaviMTLCommandQueue", "RedNaviMTLFunction", "RedNaviMTLLibrary",
                                 "RedNaviMTLDepthStencilState", "RedNaviMTLSharedEvent", "RedNaviMTLHeap"};
        for (unsigned i = 0; i < sizeof(classes) / sizeof(classes[0]); i++) { Class c = objc_getClass(classes[i]); if (c) rn_add_default_resolver(c); }
    }
    // Command queues: every newCommandQueue* method of the superclass chain (the base class would call them in a loop, see M6_ACCELERATOR_STUDY.md section 10).
    for (Class c = sup; c && c != [NSObject class]; c = class_getSuperclass(c)) {
        unsigned n = 0;
        Method *list = class_copyMethodList(c, &n);
        for (unsigned i = 0; i < n; i++) {
            SEL sel = method_getName(list[i]);
            if (strncmp(sel_getName(sel), "newCommandQueue", 15) != 0) continue;
            const char *enc = method_getTypeEncoding(list[i]);
            // one block for the three shapes: all take at most one argument in a register that is ignored
            IMP imp = imp_implementationWithBlock(^uintptr_t(id self) {
                if (!rn_gate()) { rn_log("-%s: RN_METAL_COMPUTE is not set, answering nil", sel_getName(sel)); return 0; }
                return (uintptr_t)CFBridgingRetain([[RedNaviMTLCommandQueue alloc] initWithDevice:(id<MTLDevice>)self]);
            });
            if (class_addMethod(k, sel, imp, enc)) rn_log("installed -%s (%s) of %s", sel_getName(sel), enc ? enc : "?", class_getName(c));
        }
        free(list);
    }
    // The device's name. The base class answers "Apple" (for name and vendorName), and AppleMetalOpenGLRenderer (GLDDeviceRec::initWithDisplayMask) only accepts a device whose
    // name contains AMD or ATI, NVIDIA or Intel: anything else is "Unknown GPU!!" and an assertion, so no OpenGL context (2026-11-21). The RADV device name contains AMD.
    // WindowServer keeps the base class's answers for now: whether QuartzCore picks vendor-specific paths by name is not known, and the compositor works as it is.
    {
        extern const char *getprogname(void);
        if (strcmp(getprogname(), "WindowServer") != 0) {
            SEL sn = sel_registerName("name"), sv = sel_registerName("vendorName");
            Method mn = class_getInstanceMethod(sup, sn), mv = class_getInstanceMethod(sup, sv);
            IMP on = mn ? method_getImplementation(mn) : NULL, ov = mv ? method_getImplementation(mv) : NULL;
            class_addMethod(k, sn, imp_implementationWithBlock(^id(id self) {
                rn_vk *vk = rn_gate() ? rn_vk_shared() : NULL;
                if (vk && getenv("RN_DEVICE_NAME")) return [NSString stringWithUTF8String:getenv("RN_DEVICE_NAME")];   // experiment: which kernels MPS picks by the name
                return vk ? [NSString stringWithUTF8String:rn_vk_device_name(vk)] : (on ? ((id(*)(id, SEL))on)(self, sn) : nil);
            }), "@16@0:8");
            class_addMethod(k, sv, imp_implementationWithBlock(^id(id self) {
                if (rn_gate() && rn_vk_shared() && getenv("RN_DEVICE_VENDOR")) return [NSString stringWithUTF8String:getenv("RN_DEVICE_VENDOR")];
                return rn_gate() && rn_vk_shared() ? @"AMD" : (ov ? ((id(*)(id, SEL))ov)(self, sv) : nil);
            }), "@16@0:8");
            // Queries the GL renderer makes while it creates its device. The generic stub of plugin.m cannot answer a struct (MTLSize comes back through a hidden pointer, which the
            // stub took for self and crashed on). Sample counts: the ones RADV renders and samples (rn_vk_sample_counts), as supportsTextureSampleCount: answers.
            class_addMethod(k, sel_registerName("maxThreadsPerThreadgroup"), imp_implementationWithBlock(^MTLSize(id self) { return MTLSizeMake(1024, 1024, 1024); }), "{?=QQQ}16@0:8");
            class_addMethod(k, sel_registerName("supportsSampleCount:"), imp_implementationWithBlock(^BOOL(id self, NSUInteger n) { return rn_sample_count_ok(n); }), "c24@0:8Q16");
            class_addMethod(k, sel_registerName("gpuCoreCount"), imp_implementationWithBlock(^NSUInteger(id self) {
                rn_vk *vk = rn_gate() ? rn_vk_shared() : NULL;
                return vk ? rn_vk_compute_units(vk) : 0;
            }), "Q16@0:8");
        }
    }
    // Buffers
    SEL s1 = sel_registerName("newBufferWithLength:options:");
    Method m1 = class_getInstanceMethod(sup, s1);
    rn_imp_len_opt o1 = m1 ? (rn_imp_len_opt)method_getImplementation(m1) : NULL;
    class_addMethod(k, s1, imp_implementationWithBlock(^uintptr_t(id self, NSUInteger length, NSUInteger options) {
        if (!rn_gate()) return o1 ? o1(self, s1, length, options) : 0;
        return (uintptr_t)CFBridgingRetain([[RedNaviMTLBuffer alloc] initWithDevice:(id<MTLDevice>)self length:length options:options]);
    }), m1 ? method_getTypeEncoding(m1) : "@32@0:8Q16Q24");
    SEL s2 = sel_registerName("newBufferWithBytes:length:options:");
    Method m2 = class_getInstanceMethod(sup, s2);
    rn_imp_bytes o2 = m2 ? (rn_imp_bytes)method_getImplementation(m2) : NULL;
    class_addMethod(k, s2, imp_implementationWithBlock(^uintptr_t(id self, const void *bytes, NSUInteger length, NSUInteger options) {
        if (!rn_gate()) return o2 ? o2(self, s2, bytes, length, options) : 0;
        RedNaviMTLBuffer *b = [[RedNaviMTLBuffer alloc] initWithDevice:(id<MTLDevice>)self length:length options:options];
        if (b && bytes && ![b rn_fill:bytes length:length]) return 0;
        return (uintptr_t)CFBridgingRetain(b);
    }), m2 ? method_getTypeEncoding(m2) : "@40@0:8r^v16Q24Q32");
    SEL s2b = sel_registerName("newBufferWithBytesNoCopy:length:options:deallocator:");
    Method m2b = class_getInstanceMethod(sup, s2b);
    typedef uintptr_t (*rn_imp_nocopy)(id, SEL, void *, NSUInteger, NSUInteger, id);
    rn_imp_nocopy o2b = m2b ? (rn_imp_nocopy)method_getImplementation(m2b) : NULL;
    class_addMethod(k, s2b, imp_implementationWithBlock(^uintptr_t(id self, void *bytes, NSUInteger length, NSUInteger options, void (^dealloc)(void *, NSUInteger)) {
        if (!rn_gate()) return o2b ? o2b(self, s2b, bytes, length, options, dealloc) : 0;
        rn_force_host_ = YES;
        RedNaviMTLBuffer *b = [[RedNaviMTLBuffer alloc] initWithDevice:(id<MTLDevice>)self length:length options:options];
        rn_force_host_ = NO;
        if (!b) return 0;
        b->userPtr = bytes; b->userDealloc = [dealloc copy];
        memcpy(rn_vk_buffer_contents(b->b), bytes, length);
        @synchronized([RedNaviMTLBuffer class]) { [[RedNaviMTLBuffer noCopyBuffers] addObject:b]; }
        rn_log("buffer over caller memory: %lu bytes at %p", (unsigned long)length, bytes);
        return (uintptr_t)CFBridgingRetain(b);
    }), m2b ? method_getTypeEncoding(m2b) : "@48@0:8^v16Q24Q32@?40");
    // Textures and sampler states
    SEL s7 = sel_registerName("newTextureWithDescriptor:");
    Method m7 = class_getInstanceMethod(sup, s7);
    imp_fn_err1 o7 = m7 ? (imp_fn_err1)method_getImplementation(m7) : NULL;
    class_addMethod(k, s7, imp_implementationWithBlock(^uintptr_t(id self, MTLTextureDescriptor *desc) {
        if (!rn_gate()) return o7 ? o7(self, s7, desc) : 0;
        return (uintptr_t)CFBridgingRetain([[RedNaviMTLTexture alloc] initWithDevice:(id<MTLDevice>)self descriptor:desc]);
    }), m7 ? method_getTypeEncoding(m7) : "@24@0:8@16");
    rn_install_io(k);                                // Metal I/O (see rn_mtl3_io.inc)
    // Shared textures (see rn_mtl3_shared_texture.inc)
    {
        SEL sst = sel_registerName("newSharedTextureWithDescriptor:"), ssh = sel_registerName("newSharedTextureWithHandle:");
        class_addMethod(k, sst, imp_implementationWithBlock(^uintptr_t(id self, MTLTextureDescriptor *desc) {
            if (!rn_gate()) return 0;
            return (uintptr_t)CFBridgingRetain(rn_new_shared_texture((id<MTLDevice>)self, desc));
        }), "@24@0:8@16");
        class_addMethod(k, ssh, imp_implementationWithBlock(^uintptr_t(id self, id handle) {
            if (!rn_gate()) return 0;
            return (uintptr_t)CFBridgingRetain(rn_new_texture_from_shared_handle((id<MTLDevice>)self, handle));
        }), "@24@0:8@16");
    }
    // Residency sets (macOS 15; see rn_mtl3_residency.inc)
    {
        SEL srs = sel_registerName("newResidencySetWithDescriptor:error:");
        class_addMethod(k, srs, imp_implementationWithBlock(^uintptr_t(id self, id desc, NSError **err) {
            if (err) *err = nil;
            if (!rn_gate()) return 0;
            NSString *label = [desc respondsToSelector:@selector(label)] ? [desc label] : nil;
            NSUInteger cap = [desc respondsToSelector:@selector(initialCapacity)] ? [(MTLResidencySetDescriptor *)desc initialCapacity] : 0;
            return (uintptr_t)CFBridgingRetain([[RedNaviMTLResidencySet alloc] initWithDevice:(id<MTLDevice>)self label:label capacity:cap]);
        }), "@32@0:8@16^@24");
    }
    // Heaps (see RedNaviMTLHeap)
    SEL sh = sel_registerName("newHeapWithDescriptor:");
    Method mh = class_getInstanceMethod(sup, sh);
    typedef uintptr_t (*imp_heap)(id, SEL, id);
    imp_heap oh = mh ? (imp_heap)method_getImplementation(mh) : NULL;
    class_addMethod(k, sh, imp_implementationWithBlock(^uintptr_t(id self, MTLHeapDescriptor *desc) {
        if (!rn_gate()) return oh ? oh(self, sh, desc) : 0;
        return (uintptr_t)CFBridgingRetain([[RedNaviMTLHeap alloc] initWithDevice:(id<MTLDevice>)self descriptor:desc]);
    }), mh ? method_getTypeEncoding(mh) : "@24@0:8@16");
    // Events (the first one of this process's plug-in creates a shared memory object per event)
    SEL se1 = sel_registerName("newSharedEvent"), se2 = sel_registerName("newEvent"), se3 = sel_registerName("newSharedEventWithHandle:");
    Method me1 = class_getInstanceMethod(sup, se1), me2 = class_getInstanceMethod(sup, se2), me3 = class_getInstanceMethod(sup, se3);
    typedef uintptr_t (*imp_noarg)(id, SEL);
    typedef uintptr_t (*imp_onearg)(id, SEL, id);
    imp_noarg oe1 = me1 ? (imp_noarg)method_getImplementation(me1) : NULL, oe2 = me2 ? (imp_noarg)method_getImplementation(me2) : NULL;
    imp_onearg oe3 = me3 ? (imp_onearg)method_getImplementation(me3) : NULL;
    class_addMethod(k, se1, imp_implementationWithBlock(^uintptr_t(id self) {
        if (!rn_gate()) return oe1 ? oe1(self, se1) : 0;
        return (uintptr_t)CFBridgingRetain([[RedNaviMTLSharedEvent alloc] initWithDevice:(id<MTLDevice>)self shmName:nil create:YES]);
    }), me1 ? method_getTypeEncoding(me1) : "@16@0:8");
    class_addMethod(k, se2, imp_implementationWithBlock(^uintptr_t(id self) {
        if (!rn_gate()) return oe2 ? oe2(self, se2) : 0;
        return (uintptr_t)CFBridgingRetain([[RedNaviMTLSharedEvent alloc] initWithDevice:(id<MTLDevice>)self shmName:nil create:YES]);
    }), me2 ? method_getTypeEncoding(me2) : "@16@0:8");
    class_addMethod(k, se3, imp_implementationWithBlock(^uintptr_t(id self, id handle) {
        if (!rn_gate() || ![handle isKindOfClass:[RedNaviSharedEventHandle class]]) return oe3 ? oe3(self, se3, handle) : 0;
        RedNaviSharedEventHandle *h = handle;
        if (!h->shmName) return (uintptr_t)CFBridgingRetain(h->local);     // nil for a handle that came from another process
        return (uintptr_t)CFBridgingRetain([[RedNaviMTLSharedEvent alloc] initWithDevice:(id<MTLDevice>)self shmName:h->shmName create:NO]);
    }), me3 ? method_getTypeEncoding(me3) : "@24@0:8@16");
    SEL s7b = sel_registerName("newTextureWithDescriptor:iosurface:plane:");
    Method m7b = class_getInstanceMethod(sup, s7b);
    typedef uintptr_t (*imp_tex_io)(id, SEL, id, IOSurfaceRef, NSUInteger);
    imp_tex_io o7b = m7b ? (imp_tex_io)method_getImplementation(m7b) : NULL;
    class_addMethod(k, s7b, imp_implementationWithBlock(^uintptr_t(id self, MTLTextureDescriptor *desc, IOSurfaceRef io, NSUInteger plane) {
        if (!rn_gate()) return o7b ? o7b(self, s7b, desc, io, plane) : 0;
        id t = [[RedNaviMTLTexture alloc] initWithDevice:(id<MTLDevice>)self descriptor:desc iosurface:io plane:plane];
        // WindowServer builds the destination of the display compositor from a texture over the display's IOSurface (WSCompositeDestinationCreateWithMetalTexture); the large ones are logged.
        static int n;
        if (io && IOSurfaceGetWidth(io) >= 1024 && n < 400) {
            n++;
            rn_log("iosurface texture #%d: surface %u %zux%zu fmt 0x%x bpr %zu plane %lu, desc fmt %lu usage 0x%lx storage %lu type %lu -> %s", n, (unsigned)IOSurfaceGetID(io), IOSurfaceGetWidth(io), IOSurfaceGetHeight(io),
                   (unsigned)IOSurfaceGetPixelFormat(io), IOSurfaceGetBytesPerRow(io), (unsigned long)plane, (unsigned long)desc.pixelFormat, (unsigned long)desc.usage, (unsigned long)desc.storageMode, (unsigned long)desc.textureType, t ? "texture" : "nil");
        }
        return (uintptr_t)CFBridgingRetain(t);
    }), m7b ? method_getTypeEncoding(m7b) : "@40@0:8@16^{__IOSurface=}24Q32");
    // Textures over the caller's memory (private Metal SPI that CoreAnimation tries for client storage images; Apple's answer on this device was nil, so the images were never drawn)
    SEL s9a = sel_registerName("newTiledTextureWithBytesNoCopy:length:descriptor:offset:bytesPerRow:");
    Method m9a = class_getInstanceMethod(sup, s9a);
    typedef uintptr_t (*imp_tile_a)(id, SEL, void *, NSUInteger, id, NSUInteger, NSUInteger);
    imp_tile_a o9a = m9a ? (imp_tile_a)method_getImplementation(m9a) : NULL;
    class_addMethod(k, s9a, imp_implementationWithBlock(^uintptr_t(id self, void *bytes, NSUInteger len, MTLTextureDescriptor *desc, NSUInteger off, NSUInteger bpr) {
        if (!rn_gate()) return o9a ? o9a(self, s9a, bytes, len, desc, off, bpr) : 0;
        return (uintptr_t)CFBridgingRetain(rn_texture_over_bytes((id<MTLDevice>)self, desc, bytes, len, off, bpr, nil));
    }), m9a ? method_getTypeEncoding(m9a) : "@56@0:8^v16Q24@32Q40Q48");
    SEL s9b = sel_registerName("newTiledTextureWithBytesNoCopy:length:deallocator:descriptor:offset:bytesPerRow:");
    Method m9b = class_getInstanceMethod(sup, s9b);
    typedef uintptr_t (*imp_tile_b)(id, SEL, void *, NSUInteger, id, id, NSUInteger, NSUInteger);
    imp_tile_b o9b = m9b ? (imp_tile_b)method_getImplementation(m9b) : NULL;
    class_addMethod(k, s9b, imp_implementationWithBlock(^uintptr_t(id self, void *bytes, NSUInteger len, void (^dealloc)(void *, NSUInteger), MTLTextureDescriptor *desc, NSUInteger off, NSUInteger bpr) {
        if (!rn_gate()) return o9b ? o9b(self, s9b, bytes, len, dealloc, desc, off, bpr) : 0;
        return (uintptr_t)CFBridgingRetain(rn_texture_over_bytes((id<MTLDevice>)self, desc, bytes, len, off, bpr, dealloc));
    }), m9b ? method_getTypeEncoding(m9b) : "@64@0:8^v16Q24@?32@40Q48Q56");
    SEL s8 = sel_registerName("newSamplerStateWithDescriptor:");
    Method m8 = class_getInstanceMethod(sup, s8);
    imp_fn_err1 o8 = m8 ? (imp_fn_err1)method_getImplementation(m8) : NULL;
    class_addMethod(k, s8, imp_implementationWithBlock(^uintptr_t(id self, MTLSamplerDescriptor *desc) {
        if (!rn_gate()) return o8 ? o8(self, s8, desc) : 0;
        return (uintptr_t)CFBridgingRetain(rn_new_sampler_state((id<MTLDevice>)self, desc));
    }), m8 ? method_getTypeEncoding(m8) : "@24@0:8@16");
    // Render pipeline states. Outside the gate everything goes to the superclass.
    typedef uintptr_t (*imp_desc_err)(id, SEL, id, NSError **);
    typedef uintptr_t (*imp_desc_opt_refl_err)(id, SEL, id, NSUInteger, void *, NSError **);
    typedef void (*imp_desc_handler)(id, SEL, id, id);
    typedef void (*imp_desc_opt_handler)(id, SEL, id, NSUInteger, id);
    SEL r1 = sel_registerName("newRenderPipelineStateWithDescriptor:error:");
    Method rm1 = class_getInstanceMethod(sup, r1);
    imp_desc_err ro1 = rm1 ? (imp_desc_err)method_getImplementation(rm1) : NULL;
    class_addMethod(k, r1, imp_implementationWithBlock(^uintptr_t(id self, id desc, NSError **error) {
        if (!rn_gate()) return ro1 ? ro1(self, r1, desc, error) : 0;
        return (uintptr_t)CFBridgingRetain(rn_render_pso_from_descriptor((id<MTLDevice>)self, desc, error));
    }), rm1 ? method_getTypeEncoding(rm1) : "@32@0:8@16^@24");
    SEL r2 = sel_registerName("newRenderPipelineStateWithDescriptor:options:reflection:error:");
    Method rm2 = class_getInstanceMethod(sup, r2);
    imp_desc_opt_refl_err ro2 = rm2 ? (imp_desc_opt_refl_err)method_getImplementation(rm2) : NULL;
    class_addMethod(k, r2, imp_implementationWithBlock(^uintptr_t(id self, id desc, NSUInteger options, void *reflection, NSError **error) {
        if (!rn_gate()) return ro2 ? ro2(self, r2, desc, options, reflection, error) : 0;
        id p = rn_render_pso_from_descriptor((id<MTLDevice>)self, desc, error);
        if (reflection) *(id __autoreleasing *)reflection = p ? rn_render_reflection(p) : nil;
        if (rn_diag && reflection) rn_log("render pipeline %p: reflection asked, options 0x%lx", (__bridge void *)p, (unsigned long)options);
        return (uintptr_t)CFBridgingRetain(p);
    }), rm2 ? method_getTypeEncoding(rm2) : "@48@0:8@16Q24^@32^@40");
    SEL r3 = sel_registerName("newRenderPipelineStateWithDescriptor:completionHandler:");
    Method rm3 = class_getInstanceMethod(sup, r3);
    imp_desc_handler ro3 = rm3 ? (imp_desc_handler)method_getImplementation(rm3) : NULL;
    class_addMethod(k, r3, imp_implementationWithBlock(^void(id self, id desc, void (^handler)(id, NSError *)) {
        if (!rn_gate()) { if (ro3) ro3(self, r3, desc, handler); return; }
        NSError *error = nil;
        id p = rn_render_pso_from_descriptor((id<MTLDevice>)self, desc, &error);
        handler(p, error);
    }), rm3 ? method_getTypeEncoding(rm3) : "v32@0:8@16@?24");
    SEL r4 = sel_registerName("newRenderPipelineStateWithDescriptor:options:completionHandler:");
    Method rm4 = class_getInstanceMethod(sup, r4);
    imp_desc_opt_handler ro4 = rm4 ? (imp_desc_opt_handler)method_getImplementation(rm4) : NULL;
    class_addMethod(k, r4, imp_implementationWithBlock(^void(id self, id desc, NSUInteger options, void (^handler)(id, id, NSError *)) {
        if (!rn_gate()) { if (ro4) ro4(self, r4, desc, options, (id)handler); return; }
        NSError *error = nil;
        id p = rn_render_pso_from_descriptor((id<MTLDevice>)self, desc, &error);
        handler(p, p ? rn_render_reflection(p) : nil, error);
    }), rm4 ? method_getTypeEncoding(rm4) : "v40@0:8@16Q24@?32");
    // The private shader entry
    class_addMethod(k, sel_registerName("rn_newComputePipelineWithSPIRV:bufferCount:pushBytes:"), imp_implementationWithBlock(^id(id self, NSData *spirv, NSUInteger nbuf, NSUInteger push) {
        rn_vk *vk = rn_gate() ? rn_vk_shared() : NULL;
        if (!vk) return nil;
        if (nbuf == 0 || nbuf > 16) return nil;
        rn_vk_binding binds[16];
        for (unsigned i = 0; i < nbuf; i++) binds[i] = (rn_vk_binding){(uint32_t)i, 1, RN_VK_BUFFER, NULL};
        rn_vk_compute *c = rn_vk_compute_create(vk, spirv.bytes, spirv.length, (unsigned)nbuf, binds, (unsigned)push, 0);
        if (!c) { rn_log("compute pipeline from SPIR-V failed"); return nil; }
        RedNaviMTLComputePipelineState *p = [RedNaviMTLComputePipelineState new];
        p->c = c; p->nbind = (unsigned)nbuf; p->push = (unsigned)push; p->pushIndex = (unsigned)nbuf; p->spec = NO; p->dev = (id<MTLDevice>)self;
        for (unsigned i = 0; i < nbuf; i++) { p->metalIndex[i] = i; p->kind[i] = RN_VK_BUFFER; }
        return p;
    }), "@40@0:8@16Q24Q32");

    // Libraries and compute pipeline states built from them. Outside the gate everything goes to the superclass.
    typedef uintptr_t (*imp_data_err)(id, SEL, id, NSError **);
    typedef uintptr_t (*imp_fn_err)(id, SEL, id, NSError **);
    typedef uintptr_t (*imp_fn_opt_refl_err)(id, SEL, id, NSUInteger, void *, NSError **);
    typedef uintptr_t (*imp_fn_handler)(id, SEL, id, id);
    SEL s3 = sel_registerName("newLibraryWithData:error:");
    Method m3 = class_getInstanceMethod(sup, s3);
    imp_data_err o3 = m3 ? (imp_data_err)method_getImplementation(m3) : NULL;
    class_addMethod(k, s3, imp_implementationWithBlock(^uintptr_t(id self, id data, NSError **error) {
        if (!rn_gate()) return o3 ? o3(self, s3, data, error) : 0;
        const void *buf = NULL;
        size_t size = 0;
        dispatch_data_t map = dispatch_data_create_map((dispatch_data_t)data, &buf, &size);
        NSData *blob = [NSData dataWithBytes:buf length:size];
        (void)map;
        return (uintptr_t)CFBridgingRetain([[RedNaviMTLLibrary alloc] initWithDevice:(id<MTLDevice>)self data:blob error:error]);
    }), m3 ? method_getTypeEncoding(m3) : "@32@0:8@16^@24");
    {
        SEL sds = sel_registerName("newDepthStencilStateWithDescriptor:");
        Method mds = class_getInstanceMethod(sup, sds);
        typedef uintptr_t (*imp_ds)(id, SEL, id);
        imp_ds ods = mds ? (imp_ds)method_getImplementation(mds) : NULL;
        class_addMethod(k, sds, imp_implementationWithBlock(^uintptr_t(id self, id desc) {
            if (!rn_gate()) return ods ? ods(self, sds, desc) : 0;
            RedNaviMTLDepthStencilState *st = [RedNaviMTLDepthStencilState new];
            st->dev = (id<MTLDevice>)self;
            MTLDepthStencilDescriptor *dd = (MTLDepthStencilDescriptor *)desc;
            if (dd) {
                st->ds.depth_test = 1;                                 // Metal always tests; Always passes
                st->ds.depth_write = dd.depthWriteEnabled; st->ds.depth_cmp = (unsigned)dd.depthCompareFunction;
                MTLStencilDescriptor *sf[2] = {dd.frontFaceStencil, dd.backFaceStencil};
                rn_vk_stencil_face *df[2] = {&st->ds.front, &st->ds.back};
                for (int f = 0; f < 2; f++) {
                    if (!sf[f]) { *df[f] = (rn_vk_stencil_face){0, 0, 0, 7, 0xffffffffu, 0xffffffffu, 0}; continue; }
                    *df[f] = (rn_vk_stencil_face){(unsigned)sf[f].stencilFailureOperation, (unsigned)sf[f].depthStencilPassOperation, (unsigned)sf[f].depthFailureOperation, (unsigned)sf[f].stencilCompareFunction, sf[f].readMask, sf[f].writeMask, 0};
                    if (sf[f].stencilCompareFunction != MTLCompareFunctionAlways || sf[f].stencilFailureOperation != MTLStencilOperationKeep || sf[f].depthFailureOperation != MTLStencilOperationKeep || sf[f].depthStencilPassOperation != MTLStencilOperationKeep) st->ds.stencil_test = 1;
                }
            }
            return (uintptr_t)CFBridgingRetain(st);
        }), mds ? method_getTypeEncoding(mds) : "@24@0:8@16");
    }
    // Stitched libraries (CoreImage compiles a whole filter graph into one compute pipeline with them; iconservicesagent and mediaanalysisd crashed on the first one): the base class reads
    // the private data of the functions it is given, which a function of this plug-in does not have, and dereferenced a null script. The plug-in stitches the graph itself (rn_stitched_library);
    // a graph it cannot handle fails with an error, which CoreImage handles.
    {
        SEL ss = sel_registerName("newLibraryWithStitchedDescriptor:error:"), sa = sel_registerName("newLibraryWithStitchedDescriptor:completionHandler:");
        Method ms = class_getInstanceMethod(sup, ss), ma = class_getInstanceMethod(sup, sa);
        typedef uintptr_t (*imp_stitch)(id, SEL, id, NSError **);
        typedef void (*imp_stitch_async)(id, SEL, id, id);
        imp_stitch os = ms ? (imp_stitch)method_getImplementation(ms) : NULL;
        imp_stitch_async oa = ma ? (imp_stitch_async)method_getImplementation(ma) : NULL;
        class_addMethod(k, ss, imp_implementationWithBlock(^uintptr_t(id self, id desc, NSError **error) {
            if (!rn_gate()) return os ? os(self, ss, desc, error) : 0;
            return (uintptr_t)CFBridgingRetain(rn_stitched_library(self, desc, error));
        }), ms ? method_getTypeEncoding(ms) : "@32@0:8@16^@24");
        class_addMethod(k, sa, imp_implementationWithBlock(^(id self, id desc, id handler) {
            if (!rn_gate()) { if (oa) oa(self, sa, desc, handler); return; }
            dispatch_async(dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0), ^{
                NSError *e = nil;
                id lib = rn_stitched_library(self, desc, &e);
                ((void (^)(id, NSError *))handler)(lib, e);
            });
        }), ma ? method_getTypeEncoding(ma) : "v32@0:8@16@?24");
    }
    // newLibraryWithDAG:functions:error: (private): MetalPerformanceShaders stitches its uber-shaders with it, a DAG in text and the functions it names (Geekbench's MPSGraph tests,
    // 2026-11-22). The base class's version crashed on a null pointer with functions of this plug-in; rn_dag_library builds the library. RN_METAL_DAG_DUMP=1 writes each DAG and the
    // names of its functions to /tmp/rednavi-dag-<pid>-<n>.txt (the first 20).
    {
        SEL sd = sel_registerName("newLibraryWithDAG:functions:error:");
        Method md = class_getInstanceMethod(sup, sd);
        typedef uintptr_t (*imp_dag)(id, SEL, id, id, NSError **);
        imp_dag od = md ? (imp_dag)method_getImplementation(md) : NULL;
        if (md) class_addMethod(k, sd, imp_implementationWithBlock(^uintptr_t(id self, NSString *dag, NSArray *fns, NSError **error) {
            if (!rn_gate()) return od ? od(self, sd, dag, fns, error) : 0;
            static atomic_int seen;
            const int n = atomic_fetch_add(&seen, 1);
            if (n < 20 && getenv("RN_METAL_DAG_DUMP")) {
                NSMutableArray *names = [NSMutableArray array];
                for (id f in fns) [names addObject:[NSString stringWithFormat:@"%@ (%s)", [f respondsToSelector:@selector(name)] ? [f name] : @"?", class_getName(object_getClass(f))]];
                NSString *path = [NSString stringWithFormat:@"/tmp/rednavi-dag-%d-%d.txt", getpid(), n];
                NSString *body = [NSString stringWithFormat:@"functions:\n%@\n\nDAG (%@):\n%@\n", [names componentsJoinedByString:@"\n"], [dag class], [dag description]];
                [body writeToFile:path atomically:NO encoding:NSUTF8StringEncoding error:nil];
            }
            return (uintptr_t)CFBridgingRetain(rn_dag_library(self, [dag description], fns, error));
        }), method_getTypeEncoding(md));
    }
    // Binary archives (macOS 26: RenderBox, which SwiftUI apps, the Dock, Settings and Spotlight draw with, opens its precompiled shader archive on every device). The base class makes
    // the archive through +[MTLLoader sliceIDForDevice:...], which asserts for a device that has no Apple GPU slice (MTLReportFailure, the process aborts). This plug-in has no
    // archive of its own yet, so these answer with the error a device gives for an archive it cannot use, and the caller builds its shaders from the AIR library as it does without one.
    // Only on macOS 26: earlier systems keep the base class's behaviour, which did not abort.
    if (@available(macOS 26.0, *)) {
        typedef uintptr_t (*imp_ba_desc)(id, SEL, id, NSError **);
        typedef uintptr_t (*imp_ba_opts)(id, SEL, id, NSUInteger, NSError **);
        typedef uintptr_t (*imp_ba_lib)(id, SEL, NSUInteger, id, NSError **);
        NSError *(^unsupported)(void) = ^NSError *{
            return [NSError errorWithDomain:MTLBinaryArchiveDomain code:MTLBinaryArchiveErrorInvalidFile userInfo:@{NSLocalizedDescriptionKey: @"binary archives are not supported by this device"}];
        };
        SEL ba1 = sel_registerName("newBinaryArchiveWithDescriptor:error:");
        Method bm1 = class_getInstanceMethod(sup, ba1);
        imp_ba_desc bo1 = bm1 ? (imp_ba_desc)method_getImplementation(bm1) : NULL;
        class_addMethod(k, ba1, imp_implementationWithBlock(^uintptr_t(id self, id desc, NSError **error) {
            if (!rn_gate()) return bo1 ? bo1(self, ba1, desc, error) : 0;
            static int said; if (said++ < 4) rn_log("newBinaryArchiveWithDescriptor: refused (no archive support yet)");
            if (error) *error = unsupported();
            return 0;
        }), bm1 ? method_getTypeEncoding(bm1) : "@32@0:8@16^@24");
        SEL ba2 = sel_registerName("newBinaryArchiveWithDescriptor:options:error:");
        Method bm2 = class_getInstanceMethod(sup, ba2);
        imp_ba_opts bo2 = bm2 ? (imp_ba_opts)method_getImplementation(bm2) : NULL;
        class_addMethod(k, ba2, imp_implementationWithBlock(^uintptr_t(id self, id desc, NSUInteger opts, NSError **error) {
            if (!rn_gate()) return bo2 ? bo2(self, ba2, desc, opts, error) : 0;
            static int said; if (said++ < 4) rn_log("newBinaryArchiveWithDescriptor:options: refused (no archive support yet)");
            if (error) *error = unsupported();
            return 0;
        }), bm2 ? method_getTypeEncoding(bm2) : "@40@0:8@16Q24^@32");
        SEL ba3 = sel_registerName("newBinaryLibraryWithOptions:url:error:");
        Method bm3 = class_getInstanceMethod(sup, ba3);
        imp_ba_lib bo3 = bm3 ? (imp_ba_lib)method_getImplementation(bm3) : NULL;
        class_addMethod(k, ba3, imp_implementationWithBlock(^uintptr_t(id self, NSUInteger opts, id url, NSError **error) {
            if (!rn_gate()) return bo3 ? bo3(self, ba3, opts, url, error) : 0;
            static int said; if (said++ < 4) rn_log("newBinaryLibraryWithOptions:url: refused (no archive support yet)");
            if (error) *error = unsupported();
            return 0;
        }), bm3 ? method_getTypeEncoding(bm3) : "@40@0:8Q16@24^@32");
    }
    // Capabilities. The base class answers these from tables its own driver fills in, which a device made by this plug-in does not have (calling -supportsFamily: ended in a call through
    // a null pointer inside QuartzCore's Metal context setup), so they are answered here: what a discrete RDNA 3 card on macOS supports as far as the plug-in and the translator go (nothing here is read from the card; checked on the 7800 XT only). The Apple
    // GPU families, tile shaders, memoryless targets, raster order groups, SIMD-group operations and YCbCr formats are NO; native FP16 is NO so that the float variants of shaders are asked for.
    {
        SEL sfam = sel_registerName("supportsFamily:"), sfs = sel_registerName("supportsFeatureSet:");
        Method mfam = class_getInstanceMethod(sup, sfam), mfs = class_getInstanceMethod(sup, sfs);
        typedef BOOL (*imp_bool_int)(id, SEL, NSInteger);
        imp_bool_int ofam = mfam ? (imp_bool_int)method_getImplementation(mfam) : NULL, ofs = mfs ? (imp_bool_int)method_getImplementation(mfs) : NULL;
        class_addMethod(k, sfam, imp_implementationWithBlock(^BOOL(id self, NSInteger family) {
            if (!rn_gate()) return ofam ? ofam(self, sfam, family) : NO;
            // MTLGPUFamilyMac1 2001, Mac2 2002, Common1..3 3001..3003, Metal3 5001. Metal 3 implies mesh shaders, function pointers and more that the translator does not do; the
            // reference plug-in claims it only when it can. It stays YES for WindowServer, where it has run since QuartzCore's renderer came up, and is NO for every other
            // process (Chromium's Dawn and ANGLE choose paths from it; one of them hung the GPU queue, 2026-11-22, cause not known yet).
            // System Information and system_profiler read "Metal Support" from it, and only ask: they are listed too. The file /Users/Shared/rednavi-metal3 opts a process in by its name
            // (one per line) or every process (empty file).
            static int ws = -1;
            if (ws < 0) {
                const char *pn = getprogname();
                ws = !strcmp(pn, "WindowServer") || !strcmp(pn, "system_profiler") || !strcmp(pn, "System Information") || !strcmp(pn, "SystemInformation");
                FILE *mf = ws ? NULL : fopen("/Users/Shared/rednavi-metal3", "r");
                if (mf) { char l[128]; int any = 0; while (fgets(l, sizeof l, mf)) { l[strcspn(l, "\r\n")] = 0; if (!l[0]) continue; any = 1; if (!strcmp(l, pn)) ws = 1; } if (!any) ws = 1; fclose(mf); }
            }
            const BOOL yes = family == 2001 || family == 2002 || (family >= 3001 && family <= 3003) || (family == 5001 && ws);
            rn_log("supportsFamily: %ld -> %d", (long)family, yes);
            return yes;
        }), mfam ? method_getTypeEncoding(mfam) : "B24@0:8q16");
        class_addMethod(k, sfs, imp_implementationWithBlock(^BOOL(id self, NSInteger set) {
            if (!rn_gate()) return ofs ? ofs(self, sfs, set) : NO;
            const BOOL yes = set >= 10000 && set <= 10005 && set != 10002;     // as the real Intel GPU answers: macOS GPUFamily1 v1, v2, v4, GPUFamily2 v1, v2 (10002 is not one of them)
            rn_log("supportsFeatureSet: %ld -> %d", (long)set, yes);
            return yes;
        }), mfs ? method_getTypeEncoding(mfs) : "B24@0:8Q16");
        // -targetDeviceArchitecture: the binary archive loader (+[MTLLoader sliceIDForDevice:...], used by Notes through RenderBox) reads it and asserts "Target device architecture is nil"
        // when it is nil, which is what the base class answers for a device made by this plug-in. The answer is an MTLTargetDeviceArchitecture left at zero: RenderBox's archive then loads
        // without the abort (checked on the 7800 XT, 2026-11-30). The public -architecture, which the loader does not read, stays as the base class answers it.
        {
            SEL starget = sel_registerName("targetDeviceArchitecture");
            Method mt = class_getInstanceMethod(sup, starget);
            Class archClass = NSClassFromString(@"MTLTargetDeviceArchitecture");
            if (mt && archClass) {
                typedef id (*imp_id)(id, SEL);
                imp_id ot = (imp_id)method_getImplementation(mt);
                id arch = [[archClass alloc] init];
                class_addMethod(k, starget, imp_implementationWithBlock(^id(id self) { return rn_gate() ? arch : ot(self, starget); }), method_getTypeEncoding(mt));
            }
        }
        static const struct { const char *name; BOOL value; } caps[] = {
            {"supportsBufferlessClientStorageTexture", YES}, {"isHeadless", NO},   /* WindowServer composes the display with Metal only if some device is not headless (WSSystemCanCompositeWithMetal asks isHeadless of every device); this one drives a display */ {"supportsExtendedXR10Formats", NO}, {"supportsMemorylessRenderTargets", NO}, {"supportsNativeHardwareFP16", NO},
            {"supportsRasterOrderGroups", NO}, {"supportsSIMDGroup", NO}, {"supportsSIMDReduction", NO}, {"supportsSIMDShuffleAndFill", NO}, {"supportsTileShaders", NO},
            {"supportsUnalignedVertexFetch", YES},   /* Vulkan has no stride or offset alignment rule of 4 bytes for vertex buffers (RADV fetches 1-byte strides); with NO the OpenGL renderer repacks the attributes per vertex and splits instanced draws into one draw per instance with instance_id 0 (Kitty's cells, 2026-11-21) */
            {"isFramebufferReadSupported", YES}, {"supportsProgrammableBlending", YES}, {"supportsYCBCRFormats12", NO}, {"supportsYCBCRPackedFormats12", NO}, {"supportsExpectedWakeupBeforeCommitDeadline", NO},
            // what a real device answers and RADV on Navi 32 can do too (tools/mtl_limits.m lists them): QuartzCore chooses data formats and shader variants from these
            {"supports32BitFloatFiltering", YES}, {"supportsFloat16InfNanFiltering", YES}, {"supportsTextureSwizzle", YES}, {"supportsQueryTextureLOD", YES}, {"supportsInt64", YES},
            {"supportsBaseVertexInstanceDrawing", YES}, {"supportsFragmentBufferWrites", YES}, {"supportsRenderTextureWrites", YES}, {"supportsExtendedVertexFormats", YES},
            {"supportsInvariantVertexPosition", YES}, {"supportsNonUniformThreadgroupSize", YES}, {"supportsShaderMinLODClamp", YES}, {"supportsSamplerReductionMode", YES},
            {"supportsSamplerCompareFunction", YES}, {"supportsMirrorClampToEdgeSamplerMode", YES}, {"supportsBlackOrWhiteSamplerBorderColors", YES}, {"supportsFastMathInfNaNPropagation", YES},
            {"supportsFixedLinePointFillDepthGradient", YES}, {"supportsRelaxedTextureViewRequirements", YES}, {"supportsTextureOutOfBoundsReads", YES}, {"supportsLinearTextureFromSharedBuffer", YES},
            {"supportsPullModelInterpolation", YES}, {"supportsSharedTextureHandles", YES}, {"supportsDynamicAttributeStride", YES}, {"supportsCountingOcclusionQuery", YES}};
        typedef BOOL (*imp_bool)(id, SEL);
        // Multisampling, as the reference driver answers it: the sample counts Vulkan renders and samples, and 32-bit float multisample targets (RADV supports them on every count it offers).
        // Dawn and Graphite ask these before they make multisample textures and their resolve shaders (texture2d_ms).
        class_addMethod(k, sel_registerName("supportsTextureSampleCount:"), imp_implementationWithBlock(^BOOL(id self, NSUInteger n) { const BOOL y = rn_sample_count_ok(n); rn_log("supportsTextureSampleCount: %lu -> %d", (unsigned long)n, y); return y; }), "B24@0:8Q16");
        class_addMethod(k, sel_registerName("supports32BitMSAA"), imp_implementationWithBlock(^BOOL(id self) { return rn_sample_count_ok(4); }), "B16@0:8");
        for (unsigned i = 0; i < sizeof(caps) / sizeof(caps[0]); i++) {
            SEL sc = sel_registerName(caps[i].name);
            Method mc = class_getInstanceMethod(sup, sc);
            imp_bool oc = mc ? (imp_bool)method_getImplementation(mc) : NULL;
            const BOOL v = caps[i].value;
            const char *nm = caps[i].name;
            class_addMethod(k, sc, imp_implementationWithBlock(^BOOL(id self) {
                if (!rn_gate()) return oc ? oc(self, sc) : NO;
                rn_log("%s -> %d", nm, v);
                return v;
            }), mc ? method_getTypeEncoding(mc) : "B16@0:8");
        }
    }
    // macOS 26 (RenderBox, CoreAnimation) chooses paths from more features than the list above, and the system class answers them NO from tables this device does not have. Only the
    // ones the plug-in and the translator do could be YES, and only on macOS 26. None is on by default (not verified): /Users/Shared/rednavi-feat26 names them (one selector per line).
    if (@available(macOS 26.0, *)) {
        NSMutableArray<NSString *> *on = [NSMutableArray array];
        NSString *extra = [NSString stringWithContentsOfFile:@"/Users/Shared/rednavi-feat26" encoding:NSUTF8StringEncoding error:nil];
        for (NSString *l in [extra componentsSeparatedByCharactersInSet:[NSCharacterSet newlineCharacterSet]]) if (l.length) [on addObject:l];
        typedef BOOL (*imp_bool26)(id, SEL);
        for (NSString *name in on) {
            SEL sc = NSSelectorFromString(name);
            Method mc = class_getInstanceMethod(sup, sc);
            if (!mc || strcmp(method_getTypeEncoding(mc), "c16@0:8")) continue;
            imp_bool26 oc = (imp_bool26)method_getImplementation(mc);
            const char *nm = strdup(name.UTF8String);
            class_addMethod(k, sc, imp_implementationWithBlock(^BOOL(id self) {
                if (!rn_gate()) return oc(self, sc);
                static int said[64]; static unsigned nsaid; (void)said; (void)nsaid;
                rn_log("%s -> 1 (macOS 26)", nm);
                return YES;
            }), method_getTypeEncoding(mc));
        }
    }
    // Limits: the base class reads them from tables the vendor driver fills in, so a device made by this plug-in answers 0 (a 128 x 128 texture descriptor failed validation as "greater than
    // the maximum allowed size of 0" inside QuartzCore's context setup). The values are fixed, not read from the card: what is known of a macOS AMD device and of RADV on the 7800 XT (texture sizes and binding counts, alignments of its memory);
    // they are not checked on any other card (RADV's own limits on a Navi 33 are to be compared, docs/NAVI33_LADDER.md). The type of each answer is the type the base class method returns.
    {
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
        for (unsigned i = 0; i < sizeof(limits) / sizeof(limits[0]); i++) {
            SEL sl = sel_registerName(limits[i].name);
            Method ml = class_getInstanceMethod(sup, sl);
            if (!ml) continue;
            char rt[8]; method_getReturnType(ml, rt, sizeof(rt));
            typedef uintptr_t (*imp_u)(id, SEL);
            imp_u ol = (imp_u)method_getImplementation(ml);
            const double v = limits[i].value;
            const char *enc = method_getTypeEncoding(ml);
            switch (rt[0]) {
            case 'Q': case 'q': case 'L': case 'l':
                class_addMethod(k, sl, imp_implementationWithBlock(^uint64_t(id self) { return rn_gate() ? (uint64_t)v : (uint64_t)ol(self, sl); }), enc); break;
            case 'I': case 'i':
                class_addMethod(k, sl, imp_implementationWithBlock(^uint32_t(id self) { return rn_gate() ? (uint32_t)v : (uint32_t)ol(self, sl); }), enc); break;
            case 'f':
                class_addMethod(k, sl, imp_implementationWithBlock(^float(id self) { return (float)v; }), enc); break;
            case 'd':
                class_addMethod(k, sl, imp_implementationWithBlock(^double(id self) { return v; }), enc); break;
            default: rn_log("limit %s: return type %c not handled", limits[i].name, rt[0]); break;
            }
        }
        // -maxThreadgroupMemoryLength (MTLDevice protocol) is not on the base class: without it the call reached the generic stub, which answers 0 (Geekbench asks for it, 2026-11-22).
        // The same 32 KB as maxComputeThreadgroupMemory above.
        class_addMethod(k, sel_registerName("maxThreadgroupMemoryLength"), imp_implementationWithBlock(^NSUInteger(id self) { return 32768; }), "Q16@0:8");
        // Memory: the working set is the card's VRAM less 1 GB kept for the system (Private buffers and heaps live there), never 0; currentAllocatedSize is what this
        // process holds in VRAM and in host buffers.
        {
            SEL sw = sel_registerName("recommendedMaxWorkingSetSize"), sa = sel_registerName("currentAllocatedSize"), su = sel_registerName("hasUnifiedMemory");
            Method mw = class_getInstanceMethod(sup, sw), ma = class_getInstanceMethod(sup, sa), mu = class_getInstanceMethod(sup, su);
            typedef uint64_t (*imp_q)(id, SEL);
            typedef BOOL (*imp_b)(id, SEL);
            imp_q ow = mw ? (imp_q)method_getImplementation(mw) : NULL, oa = ma ? (imp_q)method_getImplementation(ma) : NULL;
            imp_b ou = mu ? (imp_b)method_getImplementation(mu) : NULL;
            class_addMethod(k, sw, imp_implementationWithBlock(^uint64_t(id self) {
                if (!rn_gate() || rn_is_ws()) return ow ? ow(self, sw) : 0;
                const uint64_t v = rn_vk_vram_size(rn_vk_shared());
                return v > (2ull << 30) ? v - (1ull << 30) : (v ? v : (4ull << 30));
            }), mw ? method_getTypeEncoding(mw) : "Q16@0:8");
            class_addMethod(k, sa, imp_implementationWithBlock(^NSUInteger(id self) {
                if (!rn_gate() || rn_is_ws()) return oa ? (NSUInteger)oa(self, sa) : 0;
                const long h = atomic_load(&g_proc_buf_bytes);
                return (NSUInteger)rn_vk_device_bytes() + (NSUInteger)(h > 0 ? h : 0);
            }), ma ? method_getTypeEncoding(ma) : "Q16@0:8");
            class_addMethod(k, su, imp_implementationWithBlock(^BOOL(id self) { return rn_gate() && !rn_is_ws() ? NO : (ou ? ou(self, su) : NO); }), mu ? method_getTypeEncoding(mu) : "B16@0:8");
        }
        SEL shb = sel_registerName("heapBufferSizeAndAlignWithLength:options:");
        Method mhb = class_getInstanceMethod(sup, shb);
        typedef MTLSizeAndAlign (*imp_hb)(id, SEL, NSUInteger, NSUInteger);
        imp_hb ohb = mhb ? (imp_hb)method_getImplementation(mhb) : NULL;
        class_addMethod(k, shb, imp_implementationWithBlock(^MTLSizeAndAlign(id self, NSUInteger len, NSUInteger opt) {
            if (!rn_gate() && ohb) return ohb(self, shb, len, opt);
            // what a heap here charges for it: whole 256-byte units, 256-aligned (a real device answers {len, 32}, but then the sizes MPS adds up for a heap do not cover what
            // the heap takes, and the last buffers of the heap fail)
            if (rn_is_ws()) return (MTLSizeAndAlign){len, 32};
            return (MTLSizeAndAlign){((len ? len : 1) + 255) & ~(NSUInteger)255, 256};
        }), mhb ? method_getTypeEncoding(mhb) : "{?=QQ}32@0:8Q16Q24");
        SEL sht = sel_registerName("heapTextureSizeAndAlignWithDescriptor:");
        Method mht = class_getInstanceMethod(sup, sht);
        typedef MTLSizeAndAlign (*imp_ht)(id, SEL, id);
        imp_ht oht = mht ? (imp_ht)method_getImplementation(mht) : NULL;
        class_addMethod(k, sht, imp_implementationWithBlock(^MTLSizeAndAlign(id self, MTLTextureDescriptor *desc) {
            if (!rn_gate() && oht) return oht(self, sht, desc);
            return rn_heap_texture_size(desc);
        }), mht ? method_getTypeEncoding(mht) : "{?=QQ}24@0:8@16");
        SEL smin = sel_registerName("minimumLinearTextureAlignmentForPixelFormat:");
        Method mmin = class_getInstanceMethod(sup, smin);
        typedef NSUInteger (*imp_align)(id, SEL, NSUInteger);
        imp_align omin = mmin ? (imp_align)method_getImplementation(mmin) : NULL;
        class_addMethod(k, smin, imp_implementationWithBlock(^NSUInteger(id self, NSUInteger pf) { return rn_gate() ? 256 : (omin ? omin(self, smin, pf) : 0); }), mmin ? method_getTypeEncoding(mmin) : "Q24@0:8Q16");
    }
    // Libraries from files: the URL or path of a metallib, the default library of the main bundle or another one (default.metallib in its resources). Outside the gate: the superclass.
    {
        typedef uintptr_t (*imp_url_err)(id, SEL, id, NSError **);
        typedef uintptr_t (*imp_noerr)(id, SEL);
        static uintptr_t (^load_file)(id, NSString *, NSError **) = ^uintptr_t(id self, NSString *path, NSError **error) {
            if (error) *error = nil;
            NSData *blob = path ? [NSData dataWithContentsOfFile:path] : nil;
            if (!blob) {
                rn_log("library from %s: cannot read the file", path.UTF8String);
                if (error) *error = [NSError errorWithDomain:MTLLibraryErrorDomain code:MTLLibraryErrorUnsupported userInfo:@{NSLocalizedDescriptionKey: [NSString stringWithFormat:@"cannot read %@", path]}];
                return 0;
            }
            rn_log("library from %s (%lu bytes)", path.UTF8String, (unsigned long)blob.length);
            return (uintptr_t)CFBridgingRetain([[RedNaviMTLLibrary alloc] initWithDevice:(id<MTLDevice>)self data:blob error:error]);
        };
        SEL su = sel_registerName("newLibraryWithURL:error:"), sf = sel_registerName("newLibraryWithFile:error:"), sd = sel_registerName("newDefaultLibrary"), sb = sel_registerName("newDefaultLibraryWithBundle:error:");
        Method mu = class_getInstanceMethod(sup, su), mf = class_getInstanceMethod(sup, sf), md = class_getInstanceMethod(sup, sd), mb = class_getInstanceMethod(sup, sb);
        imp_url_err ou = mu ? (imp_url_err)method_getImplementation(mu) : NULL, of = mf ? (imp_url_err)method_getImplementation(mf) : NULL, ob = mb ? (imp_url_err)method_getImplementation(mb) : NULL;
        imp_noerr od = md ? (imp_noerr)method_getImplementation(md) : NULL;
        class_addMethod(k, su, imp_implementationWithBlock(^uintptr_t(id self, NSURL *url, NSError **error) {
            if (!rn_gate()) return ou ? ou(self, su, url, error) : 0;
            return load_file(self, url.path, error);
        }), mu ? method_getTypeEncoding(mu) : "@32@0:8@16^@24");
        class_addMethod(k, sf, imp_implementationWithBlock(^uintptr_t(id self, NSString *path, NSError **error) {
            if (!rn_gate()) return of ? of(self, sf, path, error) : 0;
            return load_file(self, path, error);
        }), mf ? method_getTypeEncoding(mf) : "@32@0:8@16^@24");
        class_addMethod(k, sb, imp_implementationWithBlock(^uintptr_t(id self, NSBundle *bundle, NSError **error) {
            if (!rn_gate()) return ob ? ob(self, sb, bundle, error) : 0;
            return load_file(self, [bundle pathForResource:@"default" ofType:@"metallib"], error);
        }), mb ? method_getTypeEncoding(mb) : "@32@0:8@16^@24");
        class_addMethod(k, sd, imp_implementationWithBlock(^uintptr_t(id self) {
            if (!rn_gate()) return od ? od(self, sd) : 0;
            NSError *e = nil;
            return load_file(self, [[NSBundle mainBundle] pathForResource:@"default" ofType:@"metallib"], &e);
        }), md ? method_getTypeEncoding(md) : "@16@0:8");
    }
    SEL s4 = sel_registerName("newComputePipelineStateWithFunction:error:");
    Method m4 = class_getInstanceMethod(sup, s4);
    imp_fn_err o4 = m4 ? (imp_fn_err)method_getImplementation(m4) : NULL;
    class_addMethod(k, s4, imp_implementationWithBlock(^uintptr_t(id self, id fn, NSError **error) {
        if (!rn_gate()) return o4 ? o4(self, s4, fn, error) : 0;
        return (uintptr_t)CFBridgingRetain(rn_pso_from_function((id<MTLDevice>)self, fn, error));
    }), m4 ? method_getTypeEncoding(m4) : "@32@0:8@16^@24");
    SEL s5 = sel_registerName("newComputePipelineStateWithFunction:options:reflection:error:");
    Method m5 = class_getInstanceMethod(sup, s5);
    imp_fn_opt_refl_err o5 = m5 ? (imp_fn_opt_refl_err)method_getImplementation(m5) : NULL;
    class_addMethod(k, s5, imp_implementationWithBlock(^uintptr_t(id self, id fn, NSUInteger options, void *reflection, NSError **error) {
        if (!rn_gate()) return o5 ? o5(self, s5, fn, options, reflection, error) : 0;
        return (uintptr_t)CFBridgingRetain(rn_pso_from_function((id<MTLDevice>)self, fn, error));
    }), m5 ? method_getTypeEncoding(m5) : "@48@0:8@16Q24^@32^@40");
    SEL s6 = sel_registerName("newComputePipelineStateWithFunction:completionHandler:");
    Method m6 = class_getInstanceMethod(sup, s6);
    imp_fn_handler o6 = m6 ? (imp_fn_handler)method_getImplementation(m6) : NULL;
    class_addMethod(k, s6, imp_implementationWithBlock(^void(id self, id fn, void (^handler)(id, NSError *)) {
        if (!rn_gate()) { if (o6) o6(self, s6, fn, handler); return; }
        NSError *error = nil;
        id p = rn_pso_from_function((id<MTLDevice>)self, fn, &error);
        handler(p, error);
    }), m6 ? method_getTypeEncoding(m6) : "v32@0:8@16@?24");
    // MPS (WindowServer's blur) and others build compute pipelines from a descriptor, or with options and a handler
    typedef void (*imp_fn_opt_handler)(id, SEL, id, NSUInteger, id);
    SEL cs7 = sel_registerName("newComputePipelineStateWithFunction:options:completionHandler:");
    Method cm7 = class_getInstanceMethod(sup, cs7);
    imp_fn_opt_handler o7p = cm7 ? (imp_fn_opt_handler)method_getImplementation(cm7) : NULL;
    class_addMethod(k, cs7, imp_implementationWithBlock(^void(id self, id fn, NSUInteger options, void (^handler)(id, id, NSError *)) {
        if (!rn_gate()) { if (o7p) o7p(self, cs7, fn, options, (id)handler); return; }
        NSError *error = nil;
        id p = rn_pso_from_function((id<MTLDevice>)self, fn, &error);
        handler(p, nil, error);
    }), cm7 ? method_getTypeEncoding(cm7) : "v40@0:8@16Q24@?32");
    SEL cs8 = sel_registerName("newComputePipelineStateWithDescriptor:options:reflection:error:");
    Method cm8 = class_getInstanceMethod(sup, cs8);
    imp_fn_opt_refl_err o8p = cm8 ? (imp_fn_opt_refl_err)method_getImplementation(cm8) : NULL;
    class_addMethod(k, cs8, imp_implementationWithBlock(^uintptr_t(id self, MTLComputePipelineDescriptor *desc, NSUInteger options, void *reflection, NSError **error) {
        if (!rn_gate()) return o8p ? o8p(self, cs8, (id)desc, options, reflection, error) : 0;
        id kf = rn_linked_kernel((id<MTLDevice>)self, desc, error);
        return kf ? (uintptr_t)CFBridgingRetain(rn_pso_from_function((id<MTLDevice>)self, kf, error)) : 0;
    }), cm8 ?method_getTypeEncoding(cm8) : "@48@0:8@16Q24^@32^@40");
    // macOS 26 (QuartzCore's backdrop luma) also asks with a descriptor and no options: -newComputePipelineStateWithDescriptor:error: and ...:completionHandler:
    SEL cs10 = sel_registerName("newComputePipelineStateWithDescriptor:error:");
    Method cm10 = class_getInstanceMethod(sup, cs10);
    imp_fn_err o10p = cm10 ? (imp_fn_err)method_getImplementation(cm10) : NULL;
    class_addMethod(k, cs10, imp_implementationWithBlock(^uintptr_t(id self, MTLComputePipelineDescriptor *desc, NSError **error) {
        if (!rn_gate()) return o10p ? o10p(self, cs10, (id)desc, error) : 0;
        id kf = rn_linked_kernel((id<MTLDevice>)self, desc, error);
        return kf ? (uintptr_t)CFBridgingRetain(rn_pso_from_function((id<MTLDevice>)self, kf, error)) : 0;
    }), cm10 ? method_getTypeEncoding(cm10) : "@32@0:8@16^@24");
    SEL cs11 = sel_registerName("newComputePipelineStateWithDescriptor:completionHandler:");
    Method cm11 = class_getInstanceMethod(sup, cs11);
    imp_fn_handler o11p = cm11 ? (imp_fn_handler)method_getImplementation(cm11) : NULL;
    class_addMethod(k, cs11, imp_implementationWithBlock(^void(id self, MTLComputePipelineDescriptor *desc, void (^handler)(id, NSError *)) {
        if (!rn_gate()) { if (o11p) o11p(self, cs11, (id)desc, handler); return; }
        NSError *error = nil;
        id kf = rn_linked_kernel((id<MTLDevice>)self, desc, &error);
        id p = kf ? rn_pso_from_function((id<MTLDevice>)self, kf, &error) : nil;
        handler(p, error);
    }), cm11 ? method_getTypeEncoding(cm11) : "v32@0:8@16@?24");
    {   // which pipeline-making methods the system's device class has (macOS 26 may add some this layer does not take over)
        for (Class c = sup; c; c = class_getSuperclass(c)) {
            unsigned cnt = 0; Method *ml = class_copyMethodList(c, &cnt);
            for (unsigned i = 0; i < cnt; i++) { const char *nm = sel_getName(method_getName(ml[i])); if (strstr(nm, "ComputePipeline") || strstr(nm, "newFunction")) rn_log("device class %s has -%s", class_getName(c), nm);
                else if ((!strncmp(nm, "supports", 8) || strstr(nm, "Support")) && !strchr(nm, ':')) { Method mine = class_getInstanceMethod(k, method_getName(ml[i])); if (mine && method_getImplementation(mine) == method_getImplementation(ml[i])) {
                    // diagnostic: the answer of the system class, logged the first time each process asks (which features macOS 26 asks for and is told no)
                    const char *enc = method_getTypeEncoding(ml[i]); SEL sl = method_getName(ml[i]); IMP base = method_getImplementation(ml[i]); const char *snm = strdup(nm);
                    if (enc && (enc[0] == 'c' || enc[0] == 'B')) { __block int told = 0; class_addMethod(k, sl, imp_implementationWithBlock(^BOOL(id self) { BOOL v = ((BOOL (*)(id, SEL))base)(self, sl); if (!told++) rn_log("feature asked: -%s -> %d (system class)", snm, v); return v; }), enc); }
                    else if (enc && enc[0] == 'Q') { __block int told = 0; class_addMethod(k, sl, imp_implementationWithBlock(^NSUInteger(id self) { NSUInteger v = ((NSUInteger (*)(id, SEL))base)(self, sl); if (!told++) rn_log("feature asked: -%s -> %lu (system class)", snm, (unsigned long)v); return v; }), enc); }
                } } }
            free(ml);
        }
    }
    SEL cs9 = sel_registerName("newComputePipelineStateWithDescriptor:options:completionHandler:");
    Method cm9 = class_getInstanceMethod(sup, cs9);
    imp_fn_opt_handler o9p = cm9 ? (imp_fn_opt_handler)method_getImplementation(cm9) : NULL;
    class_addMethod(k, cs9, imp_implementationWithBlock(^void(id self, MTLComputePipelineDescriptor *desc, NSUInteger options, void (^handler)(id, id, NSError *)) {
        if (!rn_gate()) { if (o9p) o9p(self, cs9, (id)desc, options, (id)handler); return; }
        NSError *error = nil;
        id kf = rn_linked_kernel((id<MTLDevice>)self, desc, &error);
        id p = kf ? rn_pso_from_function((id<MTLDevice>)self, kf, &error) : nil;
        handler(p, nil, error);
    }), cm9 ? method_getTypeEncoding(cm9) : "v40@0:8@16Q24@?32");
}
