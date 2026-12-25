// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors

// See rn_vk.h. Plain Vulkan 1.1, loaded by hand: the process may be any Metal client, so nothing here links against a Vulkan library.
#include <stdatomic.h>
#include "rn_vk.h"
#include <dlfcn.h>
#include <unistd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <dispatch/dispatch.h>
#include <sys/stat.h>
#include <mach/mach_time.h>
#include <vulkan/vulkan.h>
static int image_pool_drain(rn_vk *vk);

extern void rn_log(const char *fmt, ...) __attribute__((weak_import));

// A fence wait that ends only after the hang time. The bridge (ac_apple_iokit.c) resets a queue whose fence has not moved for 7 s while a wait goes on: the work in flight
// is lost but its fences count as signalled, so the wait returns VK_SUCCESS. Such a wait is a failure here (VK_TIMEOUT: the caller's "rc 3"), so the command buffer
// ends in an error and the failed-batch report names its draws, instead of looking complete with its results missing.
static PFN_vkWaitForFences g_wait_real;
static void (*g_fault_report)(void);   // rn_bridge_fault_report of the bridge in RADV: the VM fault and this process's mappings at that address (stderr)
#define RN_HANG_WAIT_NS 6900000000ull
static VKAPI_ATTR VkResult VKAPI_CALL rn_wait_fences(VkDevice dev, uint32_t n, const VkFence *f, VkBool32 all, uint64_t timeout) {
    const uint64_t t0 = clock_gettime_nsec_np(CLOCK_MONOTONIC);
    const VkResult r = g_wait_real(dev, n, f, all, timeout);
    const uint64_t dt = clock_gettime_nsec_np(CLOCK_MONOTONIC) - t0;
    if (r == VK_SUCCESS && timeout >= RN_HANG_WAIT_NS && dt >= RN_HANG_WAIT_NS) {
        // The kext reset the shared graphics/compute queue because no fence moved for rednavi_hang_ms (8 s by default): another client of the card hung the queue and every
        // connection's in-flight work was dropped (Resolve and the iOS simulator open at the same time is the typical case). The fence was signaled by the reset, so Vulkan is
        // still consistent and the queue is usable again; only this frame is lost. Failing the command buffer here (VK_TIMEOUT) yields MTLCommandBufferStatusError and crashes
        // clients that do not expect a lost device. Returning VK_SUCCESS loses one frame (one glitchy frame) but keeps the process alive: with two heavy clients sharing one
        // queue that is the tolerable outcome. A real hang whose queue was not reset still returns g_wait_real's VK_TIMEOUT below.
        static atomic_uint said;
        if (rn_log && atomic_fetch_add(&said, 1) < 20) rn_log("rn_vk: queue reset as hung after %.1f s: this frame is lost, the process keeps running", dt / 1e9);
        if (g_fault_report) g_fault_report();
        return VK_SUCCESS;
    }
    return r;
}

// Local sizes one compute pipeline keeps a specialized pipeline for. Geekbench tries a kernel with many threadgroup sizes (more than 16 on 2026-11-22; up to 1024 x 1 x 1).

#define FUNCS(X) \
    X(DestroyInstance) X(EnumeratePhysicalDevices) X(GetPhysicalDeviceProperties) X(GetPhysicalDeviceQueueFamilyProperties) X(GetPhysicalDeviceMemoryProperties) \
    X(CreateDevice) X(GetDeviceProcAddr) X(GetPhysicalDeviceFeatures) X(GetPhysicalDeviceFormatProperties)
#define DFUNCS(X) \
    X(CreatePipelineCache) X(GetPipelineCacheData) X(DestroyPipelineCache) \
    X(DestroyDevice) X(GetDeviceQueue) X(CreateBuffer) X(DestroyBuffer) X(GetBufferMemoryRequirements) X(AllocateMemory) X(FreeMemory) X(BindBufferMemory) X(MapMemory) \
    X(CreateShaderModule) X(DestroyShaderModule) X(CreateDescriptorSetLayout) X(DestroyDescriptorSetLayout) X(CreatePipelineLayout) X(DestroyPipelineLayout) \
    X(CreateComputePipelines) X(DestroyPipeline) X(CreateDescriptorPool) X(DestroyDescriptorPool) X(AllocateDescriptorSets) X(UpdateDescriptorSets) X(CreateCommandPool) \
    X(DestroyCommandPool) X(AllocateCommandBuffers) X(FreeCommandBuffers) X(BeginCommandBuffer) X(EndCommandBuffer) X(CmdBindPipeline) X(CmdBindDescriptorSets) \
    X(CmdPushConstants) X(CmdDispatch) X(CmdPipelineBarrier) X(CreateFence) X(DestroyFence) X(WaitForFences) X(QueueSubmit) X(ResetDescriptorPool) X(ResetFences) X(ResetCommandBuffer) \
    X(GetImageSubresourceLayout) X(GetMemoryHostPointerPropertiesEXT) X(CreateImage) X(DestroyImage) X(GetImageMemoryRequirements) X(BindImageMemory) X(CreateImageView) X(DestroyImageView) X(CreateSampler) X(DestroySampler) \
    X(CmdCopyBuffer) X(CmdFillBuffer) X(CmdCopyBufferToImage) X(CmdCopyImage) X(CmdBlitImage) X(CmdCopyImageToBuffer) X(CmdClearColorImage) X(CmdClearAttachments) X(CreateRenderPass) X(DestroyRenderPass) X(CreateFramebuffer) X(DestroyFramebuffer) \
    X(CreateGraphicsPipelines) X(CmdBeginRenderPass) X(CmdEndRenderPass) X(CmdSetViewport) X(CmdSetScissor) X(CmdDraw) X(CmdBindVertexBuffers) X(CmdSetBlendConstants) X(CmdBindIndexBuffer) X(CmdDrawIndexed) \
    X(CmdClearDepthStencilImage) X(CmdResolveImage) X(CmdSetStencilCompareMask) X(CmdSetStencilWriteMask) X(CmdSetStencilReference) \
    X(CreateQueryPool) X(CmdResetQueryPool) X(CmdWriteTimestamp) X(GetQueryPoolResults) \
    X(GetBufferDeviceAddressKHR) X(CmdSetDepthTestEnableEXT) X(CmdSetDepthWriteEnableEXT) X(CmdSetDepthCompareOpEXT) X(CmdSetStencilTestEnableEXT) X(CmdSetStencilOpEXT)

struct rn_vk {
    void *lib;
    PFN_vkGetInstanceProcAddr gipa;
    VkInstance inst;
    VkPhysicalDevice pd;
    VkPhysicalDeviceMemoryProperties mp;
    VkDeviceSize storageAlign;
    VkDeviceSize maxStorageRange;               // maxStorageBufferRange: the longest buffer a shader can address
    VkSampleCountFlags sampleCounts;
    char name[VK_MAX_PHYSICAL_DEVICE_NAME_SIZE];
    uint32_t computeUnits;
    VkDevice dev;
    VkQueue queue;
    int bindless;                               // the device has descriptor indexing: a global set 2 of sampled images and samplers that argument buffers index (rn_vk_bindless_*)
    VkDescriptorSetLayout bdsl, edsl;           // that set's layout, and an empty one for set 1
    VkDescriptorPool bpool;
    VkDescriptorSet bset;
    uint32_t bnext[2], *bfree[2], bfreeN[2], bfreeCap[2];   // slot allocators: images (0) and samplers (1); slot 0 is the null handle
    uint32_t family;
    VkCommandPool pool;
    VkDescriptorPool rpool; uint32_t rpoolSets, rpoolCnt[5];   // the render pass's descriptor pool, kept and reset (a pool owns a buffer object: creating one per pass cost kernel calls each time)
    VkCommandBuffer rcb; VkFence rfence;                      // and its command buffer and fence
    VkPipelineCache pcache; unsigned pcnew; uint64_t pcsaved; // the pipeline cache, kept on disk between runs (RADV compiles a shader the first time an effect shows up: hundreds of ms)
    int eds;                                   // VK_EXT_extended_dynamic_state is enabled: the depth and stencil state of a draw is set with commands
    int dcc;                                   // VK_EXT_depth_clip_control is enabled: OpenGL pipelines can clip z to [-w, w] (negativeOneToOne)
    int brec, brc;                             // render passes are being recorded into rcb (one submit for all of a command buffer's passes); the failure a nested flush had
    struct rn_vk_buffer **retiredBuf; unsigned nretired, capretired;   // buffers released while a batch was recording: destroyed (or cached for reuse) once its submit has finished (Darren's retire list, simplified: every submit here is waited for)
    VkFramebuffer *bfb; unsigned nbfb, capbfb; // framebuffers of the recorded passes, destroyed after the submit
    struct rn_vk_image **bimg; unsigned nbimg, capbimg;   // images the recorded work uses (pending until the submit has finished)
    uint32_t rpoolUsedSets, rpoolUsed[5];      // what the recorded passes have taken from the descriptor pool
    unsigned bdisp;                            // dispatches recorded since the last submit
    VkQueryPool spq; int spOn, spN; double spStart, spEnd, spBusy;   // GPU time of each batch submit (a timestamp at its start and end): the span of a Metal command buffer's work (rn_vk_gpu_span)
    VkQueryPool qp; unsigned nq; float tsPeriod; struct { unsigned kernel; uint64_t mem[3]; } qrec[256];   // profile (/Users/Shared/rednavi-prof): a timestamp pair per batched dispatch
    struct { rn_vk_buffer *b; size_t size, used, sent; uint8_t *ram; } arena[64]; unsigned narena, acur; size_t apos;   // constant data (setBytes) of batched dispatches (rn_vk_batch_bytes)
    int bopen;                                 // rn_vk_batch_begin calls not yet ended (the thread that holds the batch lock has a batch open): dispatches are recorded into it
    struct { rn_vk_buffer *b; unsigned seq, draw; uint32_t w, h; } snap[32]; struct { rn_vk_image *im; rn_vk_buffer *b; } aft[64]; unsigned naft;   // the small images read back right after their upload (capture only)
    unsigned nsnap;   // pass-capture snapshots waiting for the batch to run (rn_vk_snap_on)
    int bda;                                   // VK_KHR_buffer_device_address is enabled: every buffer has a 64-bit GPU address (rn_vk_buffer_address) and its memory is allocated for it
    int ssc;                                   // VK_EXT_subgroup_size_control is enabled (only with RN_W32): wave32 can be asked for per pipeline
    int hostimport;                            // the device has VK_EXT_external_memory_host: host memory (an IOSurface's) can back an image
    struct rn_vk_buffer *bounce; size_t bounceOff, bounceWant;        // copies between an image and host memory go through this buffer in VRAM (bounce_for); bump-allocated per batch so Y/UV planes do not serialize
#define RN_CLR_SCRATCH_MAX 16
    struct rn_vk_image *clrScratch[RN_CLR_SCRATCH_MAX]; unsigned clrScratchNext;   // cached scratch / color feedback snapshot images
#define X(n) PFN_vk##n n;
    FUNCS(X)
    DFUNCS(X)
#undef X
};

struct rn_vk_buffer { VkBuffer buf; VkDeviceMemory mem; void *map; size_t size; int sub; int vram; int slow; int dev; uint64_t addr; };   // vram: in CPU-visible VRAM (rn_vk_buffer_create_vram), counted in g_vram_bytes   // slow: the CPU reads it over the bus (reads_slowly)   // sub: bound to the memory of another buffer (rn_vk_buffer_create_in), which owns mem
struct rn_vk_image { int rnfmt; int pending; rn_vk_image *base; rn_vk *vk; VkImage img; VkImageView view, view0; uint32_t levels, blevel, bslice, blayers; size_t hbytes; VkDeviceMemory mem; rn_vk_buffer *stage; VkFormat fmt; uint32_t w, h, d; int array; unsigned texel; int storage, color, initialized, dirty; int hostmem; void *hostptr; size_t hostpitch; rn_vk_buffer *over; int gpudirty; uint8_t *rec, *sub, *aft; size_t recn; int aftok; uint32_t samples; int unzeroed; rn_vk_image *storeProxy; uint32_t bslot; VkDeviceSize memsize; uint32_t memtype; int swizzled; uint32_t listed; };   // listed: see image_first_in_list; memsize/memtype: set when mem came from image_mem_alloc (poolable); unzeroed: the host copy stands for zeros that have not been written into it yet (stage_zero); gpudirty: a render pass wrote the image and the host copy is older; samples: 0 or 1 for a plain image, else a multisample image (rn_vk_image_create_ms)
// Every submit goes through here. The CPU writes CPU-visible VRAM (setBytes arena, small buffers) through the BAR, which is write-combined: those stores can still sit in the
// core's write-combining buffers when the card starts, and the card then reads older bytes (Geekbench's Feature Matching failed its validation about every second run). sfence drains them.
static inline VkResult rn_qsubmit(rn_vk *vk, VkQueue q, uint32_t n, const VkSubmitInfo *si, VkFence f) { __builtin_ia32_sfence(); return vk->QueueSubmit(q, n, si, f); }
#define RN_IMG_MS(im) ((im)->samples > 1)
// A 2D array keeps its layers in d like the depth of a 3D image (the host copy is the same: slice after slice), but Vulkan wants them as array layers.
#define RN_IMG_LAYERS(im) ((im)->array ? (im)->d : 1u)
#define RN_IMG_DEPTH(im) ((im)->array ? 1u : (im)->d)
// A new image's host copy reads as zeros, but writing them takes milliseconds for a large image, and most images never use the copy (the card writes them, or fills them from a
// buffer). So they are written at the first use of the copy: every path that reads it, or hands it to the host, calls this first on the root image.
static pthread_mutex_t g_zero_mu = PTHREAD_MUTEX_INITIALIZER;
static rn_vk *g_stage_vk;
static rn_vk_buffer *rn_vk_buffer_create_opt(rn_vk *vk, size_t bytes, int zero_cached);
static rn_vk_buffer *stage_ensure_opt(rn_vk *vk, rn_vk_image *r, int zero_cached) {
    rn_vk_buffer *st = __atomic_load_n(&r->stage, __ATOMIC_ACQUIRE);
    if (st) return st;
    rn_vk *use = vk ? vk : (r->vk ? r->vk : g_stage_vk);
    if (!use || !r->hbytes) return NULL;
    rn_vk_buffer *nb = rn_vk_buffer_create_opt(use, r->hbytes, zero_cached);
    if (!nb) return NULL;
    pthread_mutex_lock(&g_zero_mu);
    st = r->stage;
    if (!st) { __atomic_store_n(&r->stage, nb, __ATOMIC_RELEASE); st = nb; nb = NULL; }
    pthread_mutex_unlock(&g_zero_mu);
    if (nb) rn_vk_buffer_destroy(use, nb);
    return st;
}
static rn_vk_buffer *stage_ensure(rn_vk *vk, rn_vk_image *r) { return stage_ensure_opt(vk, r, 1); }
static void stage_zero(rn_vk_image *r) {
    rn_vk_buffer *st = stage_ensure(NULL, r);
    if (!st || !__atomic_load_n(&r->unzeroed, __ATOMIC_ACQUIRE)) return;
    pthread_mutex_lock(&g_zero_mu);
    if (r->unzeroed) { memset(rn_vk_buffer_contents(st), 0, r->hbytes); __atomic_store_n(&r->unzeroed, 0, __ATOMIC_RELEASE); }
    pthread_mutex_unlock(&g_zero_mu);
}
// Mipmap levels: the host copy holds them one after the other, level 0 first, each with all its layers (or depth slices). A level halves width, height and the depth of a 3D image,
// never the layers of an array. `view` spans every level (sampling), `view0` only level 0 (attachments and storage images, which Vulkan allows one level for); one level: the same view.
static uint32_t lvl_dim(uint32_t v, uint32_t l) { v >>= l; return v ? v : 1u; }
static size_t level_bytes(const rn_vk_image *r, uint32_t l) { return (size_t)lvl_dim(r->w, l) * lvl_dim(r->h, l) * (r->array ? r->d : lvl_dim(r->d, l)) * r->texel; }
static size_t level_offset(const rn_vk_image *r, uint32_t l) { size_t o = 0; for (uint32_t i = 0; i < l; i++) o += level_bytes(r, i); return o; }
static size_t all_levels_bytes(const rn_vk_image *r) { return level_offset(r, r->levels ? r->levels : 1); }
static VkBufferImageCopy level_copy(const rn_vk_image *r, uint32_t l) {
    return (VkBufferImageCopy){.bufferOffset = level_offset(r, l), .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, l, 0, RN_IMG_LAYERS(r)},
                               .imageExtent = {lvl_dim(r->w, l), lvl_dim(r->h, l), r->array ? 1u : lvl_dim(r->d, l)}};
}
struct rn_vk_sampler { VkSampler s; uint32_t slot; };
static void bindless_release(rn_vk *vk, int kind, uint32_t slot);
struct rn_vk_compute {
    VkShaderModule sm; VkDescriptorSetLayout dsl; VkPipelineLayout pl; VkDescriptorPool dp; VkDescriptorSet ds;
    unsigned nbind, push, binds[RN_VK_MAX_BINDINGS], kinds[RN_VK_MAX_BINDINGS];
    int dyn;                                  // threads-dynamic kernels: 48 bytes of push constants per region
    VkSampler statics[RN_VK_MAX_BINDINGS];
    int spec;
    int w32;                                                                 // RN_W32 names the module: its pipelines run in wave32
    int bindless;                                                            // the module indexes the global set 2 (rn_vk_bindless_*): bound with each dispatch
    struct rn_variant { uint32_t l[3]; VkPipeline pipe; } *variants;     // one per local size used, grown as needed (the border groups of dispatchThreads depend on the grid)
    unsigned nvariants, cvariants;
};

static void seterr(char *err, size_t n, const char *what, long v) { if (err && n) snprintf(err, n, "%s (%ld)", what, v); }

// Where RADV and its libraries are: RN_VK_DIR, else Contents/Resources/vk of the bundle this code is in (WindowServer's sandbox maps code only from /Library/GPUBundles), else the shared folder.
const char *rn_vk_dir(void) {
    static char path[1024];
    if (path[0]) return path;
    const char *d = getenv("RN_VK_DIR");
    if (d) { snprintf(path, sizeof(path), "%s", d); return path; }
    Dl_info info;
    if (dladdr((void *)rn_vk_dir, &info) && info.dli_fname) {
        char probe[1024];
        snprintf(probe, sizeof(probe), "%s", info.dli_fname);
        char *slash = strstr(probe, "/Contents/MacOS/");
        if (slash) {
            *slash = 0;
            snprintf(path, sizeof(path), "%s/Contents/Resources/vk", probe);
            char lib[1100];
            snprintf(lib, sizeof(lib), "%s/libvulkan_radeon.dylib", path);
            if (access(lib, R_OK) == 0) return path;
        }
    }
    snprintf(path, sizeof(path), "/Library/Application Support/RedNavi/vk");
    return path;
}

// The pipeline cache: loaded from /private/var/tmp/rednavi-pipecache-<euid>.bin (the driver ignores data that is not its own or is from another version), saved after new pipelines were
// compiled, at most every 20 s. A file written by one user is not readable by the same uid's other processes only if the mode says so, hence 0644 and a write through a temporary name.
// The effective uid: WindowServer runs with uid 0 and euid 88, and a file named after uid 0 belongs to root, which it cannot replace in the sticky /private/var/tmp (each save left a
// 3.4 MB temporary file behind).
static void pipecache_path(char *path, size_t n) { snprintf(path, n, "/private/var/tmp/rednavi-pipecache-%d.bin", (int)geteuid()); }
static void pipecache_load(rn_vk *vk) {
    char path[512]; pipecache_path(path, sizeof(path));
    void *data = NULL; size_t len = 0;
    FILE *f = fopen(path, "rb");
    if (!f && strncmp(path, "/private/var/tmp/", 17) != 0) {
        char shared[128]; snprintf(shared, sizeof(shared), "/private/var/tmp/rednavi-pipecache-%d.bin", (int)getuid());
        f = fopen(shared, "rb");
    }
    if (f) {
        fseek(f, 0, SEEK_END); long sz = ftell(f); fseek(f, 0, SEEK_SET);
        if (sz > 0 && sz < (64 << 20) && (data = malloc((size_t)sz)) && fread(data, 1, (size_t)sz, f) == (size_t)sz) len = (size_t)sz; else { free(data); data = NULL; }
        fclose(f);
    }
    VkPipelineCacheCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO, .initialDataSize = len, .pInitialData = data};
    if (vk->CreatePipelineCache(vk->dev, &ci, NULL, &vk->pcache) != VK_SUCCESS) vk->pcache = VK_NULL_HANDLE;
    free(data);
}
static void pipecache_note(rn_vk *vk) {
    if (!vk->pcache) return;
    const unsigned n = __atomic_add_fetch(&vk->pcnew, 1, __ATOMIC_RELAXED);
    const uint64_t now = mach_absolute_time();
    static mach_timebase_info_data_t tb;
    if (!tb.denom) mach_timebase_info(&tb);
    if (n < 4 || (vk->pcsaved && (now - vk->pcsaved) * tb.numer / tb.denom < 20000000000ull)) return;
    vk->pcsaved = now; __atomic_store_n(&vk->pcnew, 0, __ATOMIC_RELAXED);
    size_t len = 0;
    if (vk->GetPipelineCacheData(vk->dev, vk->pcache, &len, NULL) != VK_SUCCESS || !len) return;
    void *data = malloc(len);
    if (!data) return;
    if (vk->GetPipelineCacheData(vk->dev, vk->pcache, &len, data) == VK_SUCCESS || len) {
        char path[512], tmp[544]; pipecache_path(path, sizeof(path)); snprintf(tmp, sizeof(tmp), "%s.%d", path, (int)getpid());
        const mode_t old = umask(0);
        FILE *f = fopen(tmp, "wb");
        umask(old);
        if (f) { const int ok = fwrite(data, 1, len, f) == len; fclose(f); if (!ok || rename(tmp, path) != 0) unlink(tmp); }
    }
    free(data);
}

rn_vk *rn_vk_open(const char *dir, char *err, size_t errlen) {
    if (!dir) dir = rn_vk_dir();
    char path[1024];
    snprintf(path, sizeof(path), "%s/libvulkan_radeon.dylib", dir);
    // RADV's on-disk shader cache returned wrong code for a pipeline compiled before (a QuartzCore scene drew differently on every run after the first, and right with the cache off): off.
    setenv("MESA_SHADER_CACHE_DISABLE", "true", 0);
    // Experiment (2026-11-11): the first rows of the scanout held words that look like compression metadata (0xffffffff with two-bit fields cleared, 256-byte runs of zero), and the
    // desktop shows black squares of tile size. RADV's DCC and fast clears are turned off unless /Users/Shared/rednavi-dcc exists. Unverified whether they are the cause.
    if (access("/Users/Shared/rednavi-dcc", F_OK) != 0) setenv("RADV_DEBUG", "nodcc,nofastclears", 0);
    rn_vk *vk = calloc(1, sizeof(*vk));
    if (!vk) return NULL;
    // The bridge puts mappable buffers that RADV would like in VRAM (command buffers, shaders, descriptors, upload rings) in host memory unless RN_BRIDGE_VRAM_FIRST is set: every
    // dispatch then reads them over PCIe. In VRAM, Geekbench's GPU score went from 16305 to 50995 (2026-12-11). WindowServer keeps host memory until it has been tested there;
    // RN_BRIDGE_VRAM_FIRST=0 in the environment also keeps it (the bridge only tests whether the variable exists, so it is removed then).
    {
        const char *vf = getenv("RN_BRIDGE_VRAM_FIRST");
        if (vf && vf[0] == '0') unsetenv("RN_BRIDGE_VRAM_FIRST");
        else if (!vf && strcmp(getprogname(), "WindowServer") != 0) setenv("RN_BRIDGE_VRAM_FIRST", "1", 0);
    }
    vk->lib = dlopen(path, RTLD_NOW | RTLD_LOCAL);
    if (!vk->lib) { if (err) snprintf(err, errlen, "dlopen: %s", dlerror()); free(vk); return NULL; }
    PFN_vkGetInstanceProcAddr gipa = (PFN_vkGetInstanceProcAddr)dlsym(vk->lib, "vk_icdGetInstanceProcAddr");
    typedef VkResult (*negotiate_t)(uint32_t *);
    negotiate_t neg = (negotiate_t)dlsym(vk->lib, "vk_icdNegotiateLoaderICDInterfaceVersion");
    if (!gipa) { seterr(err, errlen, "no vk_icdGetInstanceProcAddr", 0); goto fail; }
    uint32_t ver = 5;
    if (neg) neg(&ver);
    vk->gipa = gipa;

    PFN_vkCreateInstance createInstance = (PFN_vkCreateInstance)gipa(NULL, "vkCreateInstance");
    VkApplicationInfo app = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .pApplicationName = "RedNaviMTL", .apiVersion = VK_API_VERSION_1_1};
    VkInstanceCreateInfo ici = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app};
    VkResult r = createInstance(&ici, NULL, &vk->inst);
    if (r != VK_SUCCESS) { seterr(err, errlen, "vkCreateInstance", r); goto fail; }
#define X(n) vk->n = (PFN_vk##n)gipa(vk->inst, "vk" #n);
    FUNCS(X)
#undef X
    uint32_t n = 1;
    r = vk->EnumeratePhysicalDevices(vk->inst, &n, &vk->pd);
    if ((r != VK_SUCCESS && r != VK_INCOMPLETE) || n < 1) { seterr(err, errlen, "no physical device", r); goto fail; }
    VkPhysicalDeviceProperties props;
    vk->GetPhysicalDeviceProperties(vk->pd, &props);
    strlcpy(vk->name, props.deviceName, sizeof(vk->name));
    {   // compute units that are not harvested (60 on the RX 7800 XT, 54 on the RX 7700 XT)
        VkPhysicalDeviceShaderCoreProperties2AMD core = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_CORE_PROPERTIES_2_AMD};
        VkPhysicalDeviceProperties2 p2 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &core};
        PFN_vkGetPhysicalDeviceProperties2 get2 = (PFN_vkGetPhysicalDeviceProperties2)gipa(vk->inst, "vkGetPhysicalDeviceProperties2");
        if (get2) get2(vk->pd, &p2);
        vk->computeUnits = core.activeComputeUnitCount;
    }
    vk->storageAlign = props.limits.minStorageBufferOffsetAlignment ? props.limits.minStorageBufferOffsetAlignment : 4;
    vk->maxStorageRange = props.limits.maxStorageBufferRange;
    // the sample counts a multisample texture can have here: rendered into (colour and depth) and sampled
    vk->sampleCounts = props.limits.framebufferColorSampleCounts & props.limits.framebufferDepthSampleCounts & props.limits.sampledImageColorSampleCounts;
    vk->GetPhysicalDeviceMemoryProperties(vk->pd, &vk->mp);
    uint32_t nq = 0;
    vk->GetPhysicalDeviceQueueFamilyProperties(vk->pd, &nq, NULL);
    VkQueueFamilyProperties qf[8];
    if (nq > 8) nq = 8;
    vk->GetPhysicalDeviceQueueFamilyProperties(vk->pd, &nq, qf);
    int fam = -1;
    for (uint32_t i = 0; i < nq; i++) if ((qf[i].queueFlags & (VK_QUEUE_COMPUTE_BIT | VK_QUEUE_GRAPHICS_BIT)) == (VK_QUEUE_COMPUTE_BIT | VK_QUEUE_GRAPHICS_BIT)) { fam = (int)i; break; }
    if (fam < 0) { seterr(err, errlen, "no graphics and compute queue family", 0); goto fail; }
    vk->family = (uint32_t)fam;
    float prio = 1.0f;
    VkDeviceQueueCreateInfo qci = {.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueFamilyIndex = vk->family, .queueCount = 1, .pQueuePriorities = &prio};
    // Storage images are read and written without a format in the translated shaders (a Metal texture's format is the app's choice).
    VkPhysicalDeviceFeatures have, want;
    vk->GetPhysicalDeviceFeatures(vk->pd, &have);
    memset(&want, 0, sizeof(want));
    want.shaderStorageImageReadWithoutFormat = have.shaderStorageImageReadWithoutFormat;
    want.shaderStorageImageWriteWithoutFormat = have.shaderStorageImageWriteWithoutFormat;
    want.shaderInt64 = have.shaderInt64;                        // the translated vertex shaders declare Int64
    want.vertexPipelineStoresAndAtomics = have.vertexPipelineStoresAndAtomics;
    want.fragmentStoresAndAtomics = have.fragmentStoresAndAtomics;
    want.dualSrcBlend = have.dualSrcBlend;                      // MTLBlendFactorSource1Color and the like ([[color(0), index(1)]]): Skia Graphite blends coverage with them
    want.independentBlend = have.independentBlend;              // a Metal pipeline sets blending per colour attachment
    VkDeviceCreateInfo dci = {.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .queueCreateInfoCount = 1, .pQueueCreateInfos = &qci, .pEnabledFeatures = &want};
    static const char *const hostExt[] = {"VK_EXT_external_memory_host"};
    // The depth and stencil state of a draw (Metal sets it on the encoder) is dynamic state of the pipeline: first try with VK_EXT_extended_dynamic_state, then without it (no depth then).
    static const char *const bothExt[] = {"VK_EXT_external_memory_host", "VK_EXT_extended_dynamic_state"};
    VkPhysicalDeviceExtendedDynamicStateFeaturesEXT edsf = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_FEATURES_EXT, .extendedDynamicState = VK_TRUE};
    // Buffer device addresses (VK_KHR_buffer_device_address): a Metal argument buffer holds the GPU address of the buffers it points to (MTLBuffer.gpuAddress). First try with them; if
    // the device refuses, or RN_VK_NO_BDA is set, as before (gpuAddress then answers 0).
    static const char *const allExt[] = {"VK_EXT_external_memory_host", "VK_EXT_extended_dynamic_state", "VK_KHR_buffer_device_address"};
    VkPhysicalDeviceBufferDeviceAddressFeaturesKHR bdaf = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_BUFFER_DEVICE_ADDRESS_FEATURES_KHR, .bufferDeviceAddress = VK_TRUE};
    // Descriptor indexing (VK_EXT_descriptor_indexing): the global set of sampled images and samplers that argument buffers index. Tried first with the buffer addresses; without it, as before.
    static const char *const diExt[] = {"VK_EXT_external_memory_host", "VK_EXT_extended_dynamic_state", "VK_KHR_buffer_device_address", "VK_EXT_descriptor_indexing"};
    VkPhysicalDeviceDescriptorIndexingFeaturesEXT dif = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_INDEXING_FEATURES_EXT, .runtimeDescriptorArray = VK_TRUE, .descriptorBindingPartiallyBound = VK_TRUE,
                                                         .descriptorBindingSampledImageUpdateAfterBind = VK_TRUE, .descriptorBindingUpdateUnusedWhilePending = VK_TRUE, .shaderSampledImageArrayNonUniformIndexing = VK_TRUE};
    // Depth clip control (VK_EXT_depth_clip_control): OpenGL pipelines output z in [-w, w] (MTLRenderPipelineDescriptor.openGLModeEnabled).
    int haveDcc = 0;
    {
        PFN_vkEnumerateDeviceExtensionProperties edep = (PFN_vkEnumerateDeviceExtensionProperties)gipa(vk->inst, "vkEnumerateDeviceExtensionProperties");
        uint32_t next = 0;
        if (edep && edep(vk->pd, NULL, &next, NULL) == VK_SUCCESS && next) {
            VkExtensionProperties *ep = calloc(next, sizeof(*ep));
            if (ep && edep(vk->pd, NULL, &next, ep) == VK_SUCCESS)
                for (uint32_t i = 0; i < next; i++) if (strcmp(ep[i].extensionName, "VK_EXT_depth_clip_control") == 0) { haveDcc = 1; break; }
            free(ep);
        }
    }
    VkPhysicalDeviceDepthClipControlFeaturesEXT dccf = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DEPTH_CLIP_CONTROL_FEATURES_EXT, .depthClipControl = VK_TRUE};
    const char *extBuf[6];
    r = VK_ERROR_INITIALIZATION_FAILED;
    // RN_W32 (experiment): the subgroup size control of VK_EXT_subgroup_size_control as well, so that the kernels it names run in wave32 (rn_vk_compute_create)
    VkPhysicalDeviceSubgroupSizeControlFeaturesEXT sscf = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_SIZE_CONTROL_FEATURES_EXT, .subgroupSizeControl = VK_TRUE};
    if (!getenv("RN_VK_NO_BDA") && !getenv("RN_VK_NO_BINDLESS")) {
        const bool wantSsc = getenv("RN_W32") != NULL;
        for (int i = 0; i < 4; i++) extBuf[i] = diExt[i];
        if (haveDcc) {
            uint32_t nExt = 4;
            extBuf[nExt++] = "VK_EXT_depth_clip_control";
            void *tail = &dccf;
            if (wantSsc) { extBuf[nExt++] = "VK_EXT_subgroup_size_control"; dccf.pNext = &sscf; }
            dif.pNext = tail; bdaf.pNext = &dif; edsf.pNext = &bdaf;
            dci.enabledExtensionCount = nExt; dci.ppEnabledExtensionNames = extBuf; dci.pNext = &edsf;
            r = vk->CreateDevice(vk->pd, &dci, NULL, &vk->dev);
            vk->dcc = r == VK_SUCCESS;
            vk->ssc = wantSsc && r == VK_SUCCESS;
            dccf.pNext = NULL; dif.pNext = NULL; edsf.pNext = NULL; bdaf.pNext = NULL;
        }
        if (r != VK_SUCCESS && wantSsc) {
            extBuf[4] = "VK_EXT_subgroup_size_control";
            dif.pNext = &sscf; bdaf.pNext = &dif; edsf.pNext = &bdaf;
            dci.enabledExtensionCount = 5; dci.ppEnabledExtensionNames = extBuf; dci.pNext = &edsf;
            r = vk->CreateDevice(vk->pd, &dci, NULL, &vk->dev);
            vk->ssc = r == VK_SUCCESS;
            dif.pNext = NULL; edsf.pNext = NULL; bdaf.pNext = NULL;
        }
        if (r != VK_SUCCESS) {
            bdaf.pNext = &dif; edsf.pNext = &bdaf;
            dci.enabledExtensionCount = 4; dci.ppEnabledExtensionNames = diExt; dci.pNext = &edsf;
            r = vk->CreateDevice(vk->pd, &dci, NULL, &vk->dev);
            edsf.pNext = NULL; bdaf.pNext = NULL;
        }
        vk->bda = vk->bindless = r == VK_SUCCESS;
    }
    if (r != VK_SUCCESS && !getenv("RN_VK_NO_BDA")) {
        for (int i = 0; i < 3; i++) extBuf[i] = allExt[i];
        if (haveDcc) {
            extBuf[3] = "VK_EXT_depth_clip_control";
            bdaf.pNext = &dccf; edsf.pNext = &bdaf;
            dci.enabledExtensionCount = 4; dci.ppEnabledExtensionNames = extBuf; dci.pNext = &edsf;
            r = vk->CreateDevice(vk->pd, &dci, NULL, &vk->dev);
            vk->dcc = r == VK_SUCCESS;
            bdaf.pNext = NULL; edsf.pNext = NULL;
        }
        if (r != VK_SUCCESS) {
            edsf.pNext = &bdaf;
            dci.enabledExtensionCount = 3; dci.ppEnabledExtensionNames = allExt; dci.pNext = &edsf;
            r = vk->CreateDevice(vk->pd, &dci, NULL, &vk->dev);
            edsf.pNext = NULL;
        }
        vk->bda = r == VK_SUCCESS;
    }
    if (r != VK_SUCCESS) {
        for (int i = 0; i < 2; i++) extBuf[i] = bothExt[i];
        if (haveDcc) {
            extBuf[2] = "VK_EXT_depth_clip_control";
            edsf.pNext = &dccf;
            dci.enabledExtensionCount = 3; dci.ppEnabledExtensionNames = extBuf; dci.pNext = &edsf;
            r = vk->CreateDevice(vk->pd, &dci, NULL, &vk->dev);
            vk->dcc = r == VK_SUCCESS;
            edsf.pNext = NULL;
        }
        if (r != VK_SUCCESS) {
            dci.enabledExtensionCount = 2; dci.ppEnabledExtensionNames = bothExt; dci.pNext = &edsf;
            r = vk->CreateDevice(vk->pd, &dci, NULL, &vk->dev);
        }
    }
    vk->eds = r == VK_SUCCESS;
    if (r != VK_SUCCESS) { dci.pNext = NULL; dci.enabledExtensionCount = 1; dci.ppEnabledExtensionNames = hostExt; r = vk->CreateDevice(vk->pd, &dci, NULL, &vk->dev); }
    vk->hostimport = r == VK_SUCCESS;
    if (r != VK_SUCCESS) { dci.enabledExtensionCount = 0; dci.ppEnabledExtensionNames = NULL; r = vk->CreateDevice(vk->pd, &dci, NULL, &vk->dev); }   // without the extension everything is copied as before
    if (r != VK_SUCCESS) { seterr(err, errlen, "vkCreateDevice", r); goto fail; }
#define X(n) vk->n = (PFN_vk##n)vk->GetDeviceProcAddr(vk->dev, "vk" #n);
    DFUNCS(X)
#undef X
    g_wait_real = vk->WaitForFences; vk->WaitForFences = rn_wait_fences; g_fault_report = (void (*)(void))dlsym(vk->lib, "rn_bridge_fault_report");
    vk->GetDeviceQueue(vk->dev, vk->family, 0, &vk->queue);
    VkCommandPoolCreateInfo cpci = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, .queueFamilyIndex = vk->family};
    r = vk->CreateCommandPool(vk->dev, &cpci, NULL, &vk->pool);
    if (r != VK_SUCCESS) { seterr(err, errlen, "vkCreateCommandPool", r); goto fail; }
    g_stage_vk = vk;
    pipecache_load(vk);
    return vk;
fail:
    rn_vk_close(vk);
    return NULL;
}

void rn_vk_close(rn_vk *vk) {
    if (!vk) return;
    for (unsigned i = 0; i < RN_CLR_SCRATCH_MAX; i++) if (vk->clrScratch[i]) rn_vk_image_destroy(vk, vk->clrScratch[i]);
    if (vk->bounce) rn_vk_buffer_destroy(vk, vk->bounce);
    if (vk->dev && vk->pcache)vk->DestroyPipelineCache(vk->dev, vk->pcache, NULL);
    if (vk->dev && vk->pool) vk->DestroyCommandPool(vk->dev, vk->pool, NULL);
    if (vk->dev) vk->DestroyDevice(vk->dev, NULL);
    if (vk->inst) vk->DestroyInstance(vk->inst, NULL);
    if (vk->lib) dlclose(vk->lib);
    free(vk);
}

const char *rn_vk_device_name(const rn_vk *vk) { return vk->name; }
uint32_t rn_vk_compute_units(const rn_vk *vk) { return vk->computeUnits; }

// Small buffers come and go at a high rate (every draw with setVertexBytes / setFragmentBytes makes one): each is a Vulkan buffer, a buffer object in the kernel, a CPU mapping and a GPU
// address, and freeing it undoes all of that, a few kernel calls each way (the sample of the compositor showed them as the largest cost of a commit). Freed small buffers are kept, by exact
// size class (a power of two, so a buffer is up to twice the size asked for), and handed out again zeroed.
#define RN_BUF_CACHE_MAX_BYTES 65536
#define RN_BUF_CACHE_SLOTS 1024
static rn_vk_buffer *g_buf_cache[RN_BUF_CACHE_SLOTS];
static unsigned g_buf_cache_n;
static pthread_mutex_t g_buf_cache_lock = PTHREAD_MUTEX_INITIALIZER;
// Larger buffers (the host copies of window-sized textures: every image has one, and a window that changes size every frame asks for a new one each time; 2026-12-06 sample: the buffer
// creates and frees were the main cost of making and dropping a texture). Freed ones are kept by size class (a size rounded up to 1/8 of its power of two, so neighbouring sizes share a
// buffer), zeroed on reuse, bounded in count and bytes. Off with /Users/Shared/rednavi-nobigcache.
// RN_BIG_CACHE_MB=N (default 256 outside WindowServer, which keeps the limits below): keep freed buffers up to N MB each, and up to 4*N MB in all (Geekbench's Photo Filter makes and drops
// image host copies larger than 64 MB every iteration; each new one cost an allocation and a GPU mapping in the kext, about 15 ms).
static size_t big_cache_env(void) { static long v = -1; if (v < 0) { const char *e = getenv("RN_BIG_CACHE_MB"); v = e ? atol(e) : strcmp(getprogname(), "WindowServer") ? 256 : 0; } return (size_t)v; }
#define RN_BIG_CACHE_MAX_BYTES (big_cache_env() ? big_cache_env() << 20 : (64u << 20))
#define RN_BIG_CACHE_SLOTS 24
#define RN_BIG_CACHE_BYTES (big_cache_env() ? (unsigned long long)big_cache_env() << 22 : (512ull << 20))
static rn_vk_buffer *g_big_cache[RN_BIG_CACHE_SLOTS]; static unsigned g_big_cache_n; static unsigned long long g_big_cache_bytes;
static pthread_mutex_t g_big_cache_lock = PTHREAD_MUTEX_INITIALIZER;
static int big_cache_off(void) { static int v = -1; if (v < 0) v = access("/Users/Shared/rednavi-nobigcache", F_OK) == 0; return v; }
// Kept big buffers go back to the system after 5 s without a big buffer being kept or reused, so an idle process does not hold up to 4*RN_BIG_CACHE_MB of wired host memory.
static uint64_t g_big_last; static rn_vk *g_big_vk; static int g_big_trim_armed;
static void big_cache_trim(void *unused) {
    (void)unused;
    static mach_timebase_info_data_t tb; if (!tb.denom) mach_timebase_info(&tb);
    rn_vk_buffer *drop[RN_BIG_CACHE_SLOTS]; unsigned nd = 0;
    pthread_mutex_lock(&g_big_cache_lock);
    const uint64_t idle_ns = (mach_absolute_time() - g_big_last) * tb.numer / tb.denom;
    if (idle_ns >= 5000000000ull) {
        for (unsigned i = 0; i < g_big_cache_n; i++) drop[nd++] = g_big_cache[i];
        g_big_cache_n = 0; g_big_cache_bytes = 0; g_big_trim_armed = 0;
    } else dispatch_after_f(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(5000000000ull - idle_ns)), dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), NULL, big_cache_trim);
    rn_vk *vk = g_big_vk;
    pthread_mutex_unlock(&g_big_cache_lock);
    for (unsigned i = 0; i < nd; i++) { if (drop[i]->buf) vk->DestroyBuffer(vk->dev, drop[i]->buf, NULL); if (drop[i]->mem) vk->FreeMemory(vk->dev, drop[i]->mem, NULL); free(drop[i]); }
}
static size_t big_bucket(size_t n) { size_t p = 1; while (p * 2 <= n) p *= 2; const size_t step = p / 8; return (n + step - 1) / step * step; }
uint64_t rn_vk_bytesstat[2];                                  // setBytes copies and their bytes in 5 s
uint64_t rn_vk_bufstat[6];                                    // hit, miss (small), big, kept on free, dropped on free (cache full), largest big size; read by the commit statistics
static __thread char g_buf_err[96];                           // why the last rn_vk_buffer_create failed (the image creation reports it)
const char *rn_vk_buffer_last_error(void) { return g_buf_err[0] ? g_buf_err : "no reason recorded"; }
rn_vk_buffer *rn_vk_buffer_create(rn_vk *vk, size_t bytes) { return rn_vk_buffer_create_opt(vk, bytes, 1); }
static rn_vk_buffer *rn_vk_buffer_create_opt(rn_vk *vk, size_t bytes, int zero_cached) {
    g_buf_err[0] = 0;
    if (bytes > RN_BUF_CACHE_MAX_BYTES) { __atomic_fetch_add(&rn_vk_bufstat[2], 1, __ATOMIC_RELAXED); if (bytes > rn_vk_bufstat[5]) rn_vk_bufstat[5] = bytes; }
    if (bytes <= RN_BUF_CACHE_MAX_BYTES) {                       // size classes (powers of two from 256 bytes): sizes of setBytes data vary, an exact match almost never hit
        size_t cls = 256; while (cls < bytes) cls <<= 1;
        bytes = cls;
        rn_vk_buffer *hit = NULL;
        pthread_mutex_lock(&g_buf_cache_lock);
        for (unsigned i = 0; i < g_buf_cache_n; i++)
            if (g_buf_cache[i]->size == bytes) { hit = g_buf_cache[i]; g_buf_cache[i] = g_buf_cache[--g_buf_cache_n]; break; }
        pthread_mutex_unlock(&g_buf_cache_lock);
        if (hit) { __atomic_fetch_add(&rn_vk_bufstat[0], 1, __ATOMIC_RELAXED); if (zero_cached) memset(hit->map, 0, bytes ? bytes : 1); return hit; }
        __atomic_fetch_add(&rn_vk_bufstat[1], 1, __ATOMIC_RELAXED);
    }
    if (bytes > RN_BUF_CACHE_MAX_BYTES && bytes <= RN_BIG_CACHE_MAX_BYTES && !big_cache_off()) {
        bytes = big_bucket(bytes);
        rn_vk_buffer *hit = NULL;
        pthread_mutex_lock(&g_big_cache_lock);
        for (unsigned i = 0; i < g_big_cache_n; i++)
            if (g_big_cache[i]->size == bytes) { hit = g_big_cache[i]; g_big_cache[i] = g_big_cache[--g_big_cache_n]; g_big_cache_bytes -= bytes; g_big_last = mach_absolute_time(); break; }
        pthread_mutex_unlock(&g_big_cache_lock);
        if (hit) { __atomic_fetch_add(&rn_vk_bufstat[0], 1, __ATOMIC_RELAXED); if (zero_cached) memset(hit->map, 0, bytes); return hit; }
    }
    rn_vk_buffer *b = calloc(1, sizeof(*b));
    if (!b) return NULL;
    b->size = bytes;
    VkBufferCreateInfo bci = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = bytes, .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT | (vk->bda ? VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT : 0),
                              .sharingMode = VK_SHARING_MODE_EXCLUSIVE};
    VkResult vr = vk->CreateBuffer(vk->dev, &bci, NULL, &b->buf);
    if (vr != VK_SUCCESS) { snprintf(g_buf_err, sizeof(g_buf_err), "vkCreateBuffer %zu bytes: VkResult %d", bytes, (int)vr); goto fail; }
    VkMemoryRequirements mr;
    vk->GetBufferMemoryRequirements(vk->dev, b->buf, &mr);
    int mt = -1;
    const VkMemoryPropertyFlags want = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    for (uint32_t i = 0; i < vk->mp.memoryTypeCount; i++)
        if ((mr.memoryTypeBits & (1u << i)) && (vk->mp.memoryTypes[i].propertyFlags & want) == want) { mt = (int)i; break; }
    if (getenv("RN_VK_BUF_VRAM"))                                 // debugging: buffers in CPU-visible VRAM instead of host memory
        for (uint32_t i = 0; i < vk->mp.memoryTypeCount; i++)
            if ((mr.memoryTypeBits & (1u << i)) && (vk->mp.memoryTypes[i].propertyFlags & (want | VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) == (want | VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) { mt = (int)i; break; }
    if (mt < 0) { snprintf(g_buf_err, sizeof(g_buf_err), "no host-visible memory type"); goto fail; }
    if (getenv("RN_VK_BUF_VRAM")) { static int once; if (!once++) fprintf(stderr, "rn_vk: buffers in memory type %d, flags 0x%x, heap %u\n", mt, vk->mp.memoryTypes[mt].propertyFlags, vk->mp.memoryTypes[mt].heapIndex); }
    VkMemoryAllocateFlagsInfo maf = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO, .flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT};
    VkMemoryAllocateInfo mai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .pNext = vk->bda ? &maf : NULL, .allocationSize = mr.size, .memoryTypeIndex = (uint32_t)mt};
    vr = vk->AllocateMemory(vk->dev, &mai, NULL, &b->mem);
    if ((vr == VK_ERROR_OUT_OF_DEVICE_MEMORY || vr == VK_ERROR_OUT_OF_HOST_MEMORY) && image_pool_drain(vk)) vr = vk->AllocateMemory(vk->dev, &mai, NULL, &b->mem);
    if (vr != VK_SUCCESS) { snprintf(g_buf_err, sizeof(g_buf_err), "vkAllocateMemory %zu bytes: VkResult %d", (size_t)mr.size, (int)vr); goto fail; }
    vr = vk->BindBufferMemory(vk->dev, b->buf, b->mem, 0);
    if (vr != VK_SUCCESS) { snprintf(g_buf_err, sizeof(g_buf_err), "vkBindBufferMemory: VkResult %d", (int)vr); goto fail; }
    vr = vk->MapMemory(vk->dev, b->mem, 0, VK_WHOLE_SIZE, 0, &b->map);
    if (vr != VK_SUCCESS) { snprintf(g_buf_err, sizeof(g_buf_err), "vkMapMemory %zu bytes: VkResult %d", (size_t)mr.size, (int)vr); goto fail; }
    return b;
fail:
    rn_vk_buffer_destroy(vk, b);
    return NULL;
}
// A buffer over host memory the caller owns (an IOSurface's pages, page aligned): the kext wires them (RN_UC_BO_USERPTR through VK_EXT_external_memory_host) and the card copies between them and
// an image with any row pitch (rn_vk_batch_image_buffer), which a linear image over the same pages cannot do when the surface's pitch is not the driver's. No CPU mapping is made. NULL: not possible.
static __thread const char *g_image_err;
rn_vk_buffer *rn_vk_buffer_from_host(rn_vk *vk, void *ptr, size_t bytes) {
    g_image_err = "bad size";
    if (!vk || !vk->hostimport || !ptr || ((uintptr_t)ptr & 4095) || !bytes) return NULL;
    bytes = (bytes + 4095) & ~(size_t)4095;
    rn_vk_buffer *b = calloc(1, sizeof(*b));
    if (!b) return NULL;
    b->size = bytes;
    VkBufferCreateInfo bci = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = bytes, .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, .sharingMode = VK_SHARING_MODE_EXCLUSIVE};
    if (vk->CreateBuffer(vk->dev, &bci, NULL, &b->buf) != VK_SUCCESS) { g_image_err = "vkCreateBuffer (host)"; goto fail; }
    VkMemoryRequirements mr;
    vk->GetBufferMemoryRequirements(vk->dev, b->buf, &mr);
    VkMemoryHostPointerPropertiesEXT hp = {.sType = VK_STRUCTURE_TYPE_MEMORY_HOST_POINTER_PROPERTIES_EXT};
    if (vk->GetMemoryHostPointerPropertiesEXT(vk->dev, VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT, ptr, &hp) != VK_SUCCESS) { g_image_err = "vkGetMemoryHostPointerPropertiesEXT (buffer)"; goto fail; }
    int mt = -1;
    for (uint32_t i = 0; i < vk->mp.memoryTypeCount; i++)
        if ((mr.memoryTypeBits & hp.memoryTypeBits & (1u << i)) && (vk->mp.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)) { mt = (int)i; break; }
    if (mt < 0 || mr.size > bytes) { g_image_err = mt < 0 ? "no memory type for the host pointer (buffer)" : "the buffer is larger than the surface"; goto fail; }
    VkImportMemoryHostPointerInfoEXT imp = {.sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT, .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT, .pHostPointer = ptr};
    VkMemoryAllocateInfo mai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .pNext = &imp, .allocationSize = bytes, .memoryTypeIndex = (uint32_t)mt};
    { VkResult ar = vk->AllocateMemory(vk->dev, &mai, NULL, &b->mem);
      if ((ar == VK_ERROR_OUT_OF_DEVICE_MEMORY || ar == VK_ERROR_OUT_OF_HOST_MEMORY) && image_pool_drain(vk)) ar = vk->AllocateMemory(vk->dev, &mai, NULL, &b->mem);
      if (ar != VK_SUCCESS) { g_image_err = "vkAllocateMemory of the host pointer (buffer)"; goto fail; } }
    if (vk->BindBufferMemory(vk->dev, b->buf, b->mem, 0) != VK_SUCCESS) { g_image_err = "vkBindBufferMemory (host)"; goto fail; }
    return b;
fail:
    rn_vk_buffer_destroy(vk, b);
    return NULL;
}
// A buffer in CPU-visible VRAM, for the small device-only buffers that shader atomics work on: an atomic on host memory crosses PCIe as an AtomicOp (about 10 million a second
// on the RX 7800 XT, against thousands of millions in VRAM). The visible part of VRAM is small (about 78 MB, shared with every process), so a process keeps at most
// RN_VK_VRAM_BUDGET bytes there; NULL when the budget or VRAM is full, and the caller then takes host memory (rn_vk_buffer_create).
#define RN_VK_VRAM_BUDGET (24u << 20)
static _Atomic size_t g_vram_bytes;
int rn_vk_buffer_is_vram(const rn_vk_buffer *b) { return b && b->vram; }
int rn_vk_buffer_slow_read(const rn_vk_buffer *b, uint64_t bytes) { return b && b->slow && bytes >= 1024; }
// Whether a mapping from rn_vk_buffer_create_vram really is VRAM: when its visible part is full the bridge serves host memory without saying so, and the CPU should then keep
// copying. Eight reads in eight cache lines take microseconds over the bus and nanoseconds from host memory (the pages were just cleared). An interrupt in the middle can only
// make host memory look slow, which costs a copy on the card.
static int reads_slowly(const void *map) {
    const volatile uint64_t *p = map;
    const uint64_t t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    for (int i = 0; i < 8; i++) (void)p[i * 8];
    return clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0 > 1000;
}
rn_vk_buffer *rn_vk_buffer_create_vram(rn_vk *vk, size_t bytes) {
    if (getenv("RN_VK_NO_VRAM_BUFFERS")) return NULL;
    bytes = (bytes + 4095) & ~(size_t)4095;
    static size_t budget; if (!budget) budget = strcmp(getprogname(), "WindowServer") ? (160u << 20) : RN_VK_VRAM_BUDGET;   // other processes also keep Shared buffers there (compute.m)
    if (atomic_fetch_add(&g_vram_bytes, bytes) + bytes > budget) { atomic_fetch_sub(&g_vram_bytes, bytes); return NULL; }
    rn_vk_buffer *b = calloc(1, sizeof(*b));
    if (!b) { atomic_fetch_sub(&g_vram_bytes, bytes); return NULL; }
    b->size = bytes; b->vram = 1;
    VkBufferCreateInfo bci = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = bytes, .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT | (vk->bda ? VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT : 0),
                              .sharingMode = VK_SHARING_MODE_EXCLUSIVE};
    if (vk->CreateBuffer(vk->dev, &bci, NULL, &b->buf) != VK_SUCCESS) goto fail;
    VkMemoryRequirements mr;
    vk->GetBufferMemoryRequirements(vk->dev, b->buf, &mr);
    int mt = -1;
    const VkMemoryPropertyFlags want = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    for (uint32_t i = 0; i < vk->mp.memoryTypeCount; i++)
        if ((mr.memoryTypeBits & (1u << i)) && (vk->mp.memoryTypes[i].propertyFlags & want) == want) { mt = (int)i; break; }
    if (mt < 0) goto fail;
    // RADV asks for VRAM or host memory for this type, and the bridge sends such CPU-mappable requests to host memory unless told otherwise (rn_bridge_prefer_vram in
    // ac_apple_iokit.c); without the hint in the RADV library this buffer ends up in host memory, which still works
    static void (*prefer)(int);
    static int looked;
    if (!looked) { prefer = (void (*)(int))rn_vk_symbol(vk, "rn_bridge_prefer_vram"); looked = 1; }
    VkMemoryAllocateFlagsInfo maf = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO, .flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT};
    VkMemoryAllocateInfo mai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .pNext = vk->bda ? &maf : NULL, .allocationSize = mr.size, .memoryTypeIndex = (uint32_t)mt};
    if (prefer) prefer(1);
    const VkResult ar = vk->AllocateMemory(vk->dev, &mai, NULL, &b->mem);
    if (prefer) prefer(0);
    if (ar != VK_SUCCESS) goto fail;
    if (vk->BindBufferMemory(vk->dev, b->buf, b->mem, 0) != VK_SUCCESS) goto fail;
    if (vk->MapMemory(vk->dev, b->mem, 0, VK_WHOLE_SIZE, 0, &b->map) != VK_SUCCESS) goto fail;
    // VRAM comes back with what its last user left there; a new Metal buffer reads as zeros (host buffers do: fresh pages, or the cache clears them). Geekbench's Feature
    // Matching counted keypoints in a buffer that was not cleared and failed its validation about every second run.
    memset(b->map, 0, bytes);
    b->slow = reads_slowly(b->map);
    return b;
fail:
    rn_vk_buffer_destroy(vk, b);
    return NULL;
}
// A buffer over bytes [offset, offset + bytes) of parent's memory: a heap's buffers (Metal heaps) are ranges of one allocation. NULL when offset does not have the alignment the
// buffer needs. Destroying it leaves parent's memory alone; parent must outlive it.
rn_vk_buffer *rn_vk_buffer_create_in(rn_vk *vk, rn_vk_buffer *parent, size_t offset, size_t bytes) {
    if (!parent || !parent->mem || offset + bytes > parent->size) return NULL;
    rn_vk_buffer *b = calloc(1, sizeof(*b));
    if (!b) return NULL;
    b->size = bytes; b->sub = 1;
    VkBufferCreateInfo bci = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = bytes, .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT | (vk->bda ? VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT : 0),
                              .sharingMode = VK_SHARING_MODE_EXCLUSIVE};
    if (vk->CreateBuffer(vk->dev, &bci, NULL, &b->buf) != VK_SUCCESS) { free(b); return NULL; }
    VkMemoryRequirements mr;
    vk->GetBufferMemoryRequirements(vk->dev, b->buf, &mr);
    if ((mr.alignment && offset % mr.alignment) || offset + mr.size > parent->size || vk->BindBufferMemory(vk->dev, b->buf, parent->mem, offset) != VK_SUCCESS) {
        vk->DestroyBuffer(vk->dev, b->buf, NULL); free(b); return NULL;
    }
    b->map = parent->map ? (uint8_t *)parent->map + offset : NULL;     // a range of device-local memory has no CPU mapping
    b->dev = parent->dev; b->slow = parent->slow;
    return b;
}
// A buffer in VRAM the CPU cannot map (a Metal Private buffer, or the memory of a Private heap): a memory type that is DEVICE_LOCAL and not HOST_VISIBLE, which the bridge
// sends to the kext's VRAM pool (RN_BO_VRAM). The CPU-visible part of VRAM is small (about 78 MB without resizable BAR), the rest of the 16 GB is only reached this way.
// contents is NULL. The kext does not clear VRAM, and a new Metal buffer reads zero, so the buffer is filled with zeros on the card before it is handed out.
static void batch_lock(void);
static void batch_unlock(void);
static _Atomic uint64_t g_dev_bytes;                          // device-local bytes this process holds (buffers and heaps made here)
static int dev_type(rn_vk *vk, uint32_t bits) {
    for (uint32_t i = 0; i < vk->mp.memoryTypeCount; i++) {
        const VkMemoryPropertyFlags f = vk->mp.memoryTypes[i].propertyFlags;
        if ((bits & (1u << i)) && (f & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) && !(f & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)) return (int)i;
    }
    return -1;
}
rn_vk_buffer *rn_vk_buffer_create_device(rn_vk *vk, size_t bytes) {
    if (!vk || !bytes) return NULL;
    bytes = (bytes + 255) & ~(size_t)255;
    rn_vk_buffer *b = calloc(1, sizeof(*b));
    if (!b) return NULL;
    b->size = bytes;
    VkBufferCreateInfo bci = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = bytes, .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT | (vk->bda ? VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT : 0),
                              .sharingMode = VK_SHARING_MODE_EXCLUSIVE};
    if (vk->CreateBuffer(vk->dev, &bci, NULL, &b->buf) != VK_SUCCESS) goto fail;
    VkMemoryRequirements mr;
    vk->GetBufferMemoryRequirements(vk->dev, b->buf, &mr);
    const int mt = dev_type(vk, mr.memoryTypeBits);
    if (mt < 0) goto fail;
    VkMemoryAllocateFlagsInfo maf = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO, .flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT};
    VkMemoryAllocateInfo mai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .pNext = vk->bda ? &maf : NULL, .allocationSize = mr.size, .memoryTypeIndex = (uint32_t)mt};
    if (vk->AllocateMemory(vk->dev, &mai, NULL, &b->mem) != VK_SUCCESS) goto fail;
    if (vk->BindBufferMemory(vk->dev, b->buf, b->mem, 0) != VK_SUCCESS) goto fail;
    atomic_fetch_add(&g_dev_bytes, b->size); b->dev = 1;      // counted from here on (rn_vk_buffer_destroy takes it off)
    if (rn_vk_buffer_fill(vk, b, 0, bytes, 0) != 0) goto fail;
    return b;
fail:
    rn_vk_buffer_destroy(vk, b);
    return NULL;
}
int rn_vk_buffer_is_device(const rn_vk_buffer *b) { return b && b->dev; }
uint64_t rn_vk_device_bytes(void) { return atomic_load(&g_dev_bytes); }
// The size of the device-local heap (VRAM) and the longest storage buffer; 0 when not known.
uint64_t rn_vk_vram_size(rn_vk *vk) {
    uint64_t best = 0;
    if (!vk) return 0;
    for (uint32_t i = 0; i < vk->mp.memoryHeapCount; i++) if ((vk->mp.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) && vk->mp.memoryHeaps[i].size > best) best = vk->mp.memoryHeaps[i].size;
    return best;
}
uint64_t rn_vk_max_storage_range(rn_vk *vk) { return vk ? vk->maxStorageRange : 0; }
// The memory heaps and types RADV reports, for the log: "heap i SIZE MB flags F; type j heap i flags F; ..."
void rn_vk_memory_describe(rn_vk *vk, char *out, size_t n) {
    size_t o = 0; out[0] = 0;
    for (uint32_t i = 0; i < vk->mp.memoryHeapCount && o < n; i++) o += snprintf(out + o, n - o, "heap %u %llu MB flags 0x%x; ", i, (unsigned long long)(vk->mp.memoryHeaps[i].size >> 20), vk->mp.memoryHeaps[i].flags);
    for (uint32_t i = 0; i < vk->mp.memoryTypeCount && o < n; i++) o += snprintf(out + o, n - o, "type %u heap %u flags 0x%x; ", i, vk->mp.memoryTypes[i].heapIndex, vk->mp.memoryTypes[i].propertyFlags);
}

// Copies and fills between buffers on the card, for buffers the CPU cannot map. Inside an open batch they are recorded there after the work before them, in order; otherwise
// they are submitted and waited for. 0 on success.
static void buf_barrier_in(rn_vk *vk, VkCommandBuffer cb) {
    VkMemoryBarrier m = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_HOST_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
                         .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT};
    vk->CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT | VK_PIPELINE_STAGE_HOST_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &m, 0, NULL, 0, NULL);
}
static void buf_barrier_out(rn_vk *vk, VkCommandBuffer cb) {
    VkMemoryBarrier m = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
                         .dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_HOST_READ_BIT | VK_ACCESS_MEMORY_READ_BIT |
                                          VK_ACCESS_VERTEX_ATTRIBUTE_READ_BIT | VK_ACCESS_INDEX_READ_BIT | VK_ACCESS_UNIFORM_READ_BIT | VK_ACCESS_INDIRECT_COMMAND_READ_BIT};
    vk->CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT | VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &m, 0, NULL, 0, NULL);
}
typedef struct { int fill; rn_vk_buffer *src, *dst; uint64_t soff, doff, size; uint32_t value; } buf_op;
static void record_buf_op(rn_vk *vk, VkCommandBuffer cb, const buf_op *op) {
    buf_barrier_in(vk, cb);
    if (op->fill) vk->CmdFillBuffer(cb, op->dst->buf, op->doff, op->size, op->value);
    else { VkBufferCopy r = {.srcOffset = op->soff, .dstOffset = op->doff, .size = op->size}; vk->CmdCopyBuffer(cb, op->src->buf, op->dst->buf, 1, &r); }
    buf_barrier_out(vk, cb);
}
static int run_buf_op(rn_vk *vk, const buf_op *op) {
    if (!op->size) return 0;
    batch_lock();
    if (vk->brec) { record_buf_op(vk, vk->rcb, op); batch_unlock(); return 0; }
    VkCommandBuffer cb = VK_NULL_HANDLE; VkFence fence = VK_NULL_HANDLE; int rc = 2;
    VkCommandBufferAllocateInfo cba = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = vk->pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
    if (vk->AllocateCommandBuffers(vk->dev, &cba, &cb) != VK_SUCCESS) { batch_unlock(); return 2; }
    VkCommandBufferBeginInfo cbb = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    if (vk->BeginCommandBuffer(cb, &cbb) != VK_SUCCESS) goto done;
    record_buf_op(vk, cb, op);
    if (vk->EndCommandBuffer(cb) != VK_SUCCESS) goto done;
    VkFenceCreateInfo fci = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    if (vk->CreateFence(vk->dev, &fci, NULL, &fence) != VK_SUCCESS) goto done;
    VkSubmitInfo si = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cb};
    if (rn_qsubmit(vk, vk->queue, 1, &si, fence) != VK_SUCCESS) goto done;
    rc = vk->WaitForFences(vk->dev, 1, &fence, VK_TRUE, 8000000000ull) == VK_SUCCESS ? 0 : 3;
done:
    if (fence) vk->DestroyFence(vk->dev, fence, NULL);
    vk->FreeCommandBuffers(vk->dev, vk->pool, 1, &cb);
    batch_unlock();
    return rc;
}
int rn_vk_buffer_copy(rn_vk *vk, rn_vk_buffer *src, uint64_t soff, rn_vk_buffer *dst, uint64_t doff, uint64_t size) {
    if (!vk || !src || !dst || !src->buf || !dst->buf || soff + size > src->size || doff + size > dst->size) return 6;
    const buf_op op = {.src = src, .dst = dst, .soff = soff, .doff = doff, .size = size};
    return run_buf_op(vk, &op);
}
// value: the 32-bit pattern; offset and size must be multiples of 4 (Vulkan's rule), else 4.
int rn_vk_buffer_fill(rn_vk *vk, rn_vk_buffer *dst, uint64_t off, uint64_t size, uint32_t value) {
    if (!vk || !dst || !dst->buf || off + size > dst->size) return 6;
    if ((off | size) & 3) return 4;
    const buf_op op = {.fill = 1, .dst = dst, .doff = off, .size = size, .value = value};
    return run_buf_op(vk, &op);
}
void *rn_vk_buffer_contents(rn_vk_buffer *b) { return b->map; }
size_t rn_vk_buffer_length(const rn_vk_buffer *b) { return b->size; }
static void batch_lock(void); static void batch_unlock(void);
static void buffer_destroy_now(rn_vk *vk, rn_vk_buffer *b);
// A buffer released while a batch is being recorded may still be read by it: the pool could hand it to a new owner who rewrites it before the submit, and a real destroy would free it
// under the recorded commands (under GPU load the black top third of 2026-11-29 was suspected of this; not verified). The release waits for the batch lock (a batch of another thread
// is over by then) and, when this thread's own batch is still recording, is parked until batch_flush has waited for the card. darren/main dd14934 does the same with fence serials.
void rn_vk_buffer_destroy(rn_vk *vk, rn_vk_buffer *b) {
    if (!b) return;
    batch_lock();
    // Parking is opt-in (the file /Users/Shared/rednavi-retire): it had no effect on the black top third and kitty drew glitches with it installed, 2026-11-29 (bisect pending, not verified to be this).
    static int retireOn = -1;
    if (retireOn < 0) retireOn = access("/Users/Shared/rednavi-retire", F_OK) == 0;
    if (retireOn && vk->brec) {
        if (vk->nretired == vk->capretired) {
            const unsigned cap = vk->capretired ? vk->capretired * 2 : 64;
            rn_vk_buffer **n = realloc(vk->retiredBuf, cap * sizeof(*n));
            if (n) { vk->retiredBuf = n; vk->capretired = cap; }
        }
        if (vk->nretired < vk->capretired) { vk->retiredBuf[vk->nretired++] = b; batch_unlock(); return; }
    }
    buffer_destroy_now(vk, b);
    batch_unlock();
}
int rn_vk_has_buffer_addresses(rn_vk *vk) { return vk && vk->bda; }
// The 64-bit GPU address of the buffer's first byte (what a shader reads through a PhysicalStorageBuffer pointer), or 0 when the device has no buffer device addresses.
uint64_t rn_vk_buffer_address(rn_vk *vk, rn_vk_buffer *b) {
    if (!vk || !b || !vk->bda || !vk->GetBufferDeviceAddressKHR) return 0;
    if (!b->addr) {
        VkBufferDeviceAddressInfoKHR info = {.sType = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO_KHR, .buffer = b->buf};
        b->addr = vk->GetBufferDeviceAddressKHR(vk->dev, &info);
    }
    return b->addr;
}
static void buffer_destroy_now(rn_vk *vk, rn_vk_buffer *b) {
    if (b->sub) { vk->DestroyBuffer(vk->dev, b->buf, NULL); free(b); return; }
    if (b->vram) atomic_fetch_sub(&g_vram_bytes, b->size);
    if (b->dev && b->mem) atomic_fetch_sub(&g_dev_bytes, b->size);
    if (!b->vram && b->map && b->buf && b->mem && b->size <= RN_BUF_CACHE_MAX_BYTES) {
        int kept = 0;
        pthread_mutex_lock(&g_buf_cache_lock);
        if (g_buf_cache_n < RN_BUF_CACHE_SLOTS) { g_buf_cache[g_buf_cache_n++] = b; kept = 1; }
        pthread_mutex_unlock(&g_buf_cache_lock);
        __atomic_fetch_add(&rn_vk_bufstat[kept ? 3 : 4], 1, __ATOMIC_RELAXED);
        if (kept) return;
    }
    if (!b->vram && b->map && b->buf && b->mem && !b->sub && b->size > RN_BUF_CACHE_MAX_BYTES && b->size <= RN_BIG_CACHE_MAX_BYTES && b->size == big_bucket(b->size) && !big_cache_off()) {
        rn_vk_buffer *evict = NULL;
        pthread_mutex_lock(&g_big_cache_lock);
        if (g_big_cache_n == RN_BIG_CACHE_SLOTS || g_big_cache_bytes + b->size > RN_BIG_CACHE_BYTES) {
            if (g_big_cache_n) {
                evict = g_big_cache[0]; g_big_cache_bytes -= evict->size;       // the oldest goes
                memmove(&g_big_cache[0], &g_big_cache[1], (g_big_cache_n - 1) * sizeof(g_big_cache[0])); g_big_cache_n--;
            }
        }
        const int kept = g_big_cache_n < RN_BIG_CACHE_SLOTS && g_big_cache_bytes + b->size <= RN_BIG_CACHE_BYTES;
        if (kept) {
            g_big_cache[g_big_cache_n++] = b; g_big_cache_bytes += b->size; g_big_last = mach_absolute_time(); g_big_vk = vk;
            if (!g_big_trim_armed) { g_big_trim_armed = 1; dispatch_after_f(dispatch_time(DISPATCH_TIME_NOW, 5000000000ll), dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), NULL, big_cache_trim); }
        }
        pthread_mutex_unlock(&g_big_cache_lock);
        if (evict) { if (evict->buf) vk->DestroyBuffer(vk->dev, evict->buf, NULL); if (evict->mem) vk->FreeMemory(vk->dev, evict->mem, NULL); free(evict); }
        if (kept) { __atomic_fetch_add(&rn_vk_bufstat[3], 1, __ATOMIC_RELAXED); return; }
    }
    if (b->buf) vk->DestroyBuffer(vk->dev, b->buf, NULL);
    if (b->mem) vk->FreeMemory(vk->dev, b->mem, NULL);
    free(b);
}
void rn_vk_buffer_destroy_direct(rn_vk *vk, rn_vk_buffer *b) {
    if (!b) return;
    if (b->sub) { if (b->buf) vk->DestroyBuffer(vk->dev, b->buf, NULL); free(b); return; }
    if (b->vram) atomic_fetch_sub(&g_vram_bytes, b->size);
    if (b->dev && b->mem) atomic_fetch_sub(&g_dev_bytes, b->size);
    if (b->buf) vk->DestroyBuffer(vk->dev, b->buf, NULL);
    if (b->mem) vk->FreeMemory(vk->dev, b->mem, NULL);
    free(b);
}

static VkSamplerCreateInfo sampler_info(const rn_vk_sampler_desc *d) {
    static const VkSamplerAddressMode am[5] = {VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER, VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, VK_SAMPLER_ADDRESS_MODE_REPEAT,
                                               VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT, VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER};
    VkSamplerCreateInfo si = {.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    si.minFilter = d->min_filter ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    si.magFilter = d->mag_filter ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    si.mipmapMode = d->mip_filter == 2 ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST;
    for (int i = 0; i < 3; i++) (&si.addressModeU)[i] = am[d->address[i] < 5 ? d->address[i] : 1];
    // Metal's clamp_to_zero is a border of transparent black
    si.borderColor = d->border == 1 ? VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK : d->border == 2 ? VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE : VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
    for (int i = 0; i < 3; i++) if (d->address[i] == 0) si.borderColor = VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
    si.minLod = d->lod_min;
    si.maxLod = d->lod_max > 1000.0f ? 1000.0f : d->lod_max;
    if (d->mip_filter == 0) { si.minLod = 0.0f; si.maxLod = 0.25f; }   // Metal's notMipmapped samples level 0 only (0.25 is the clamp the Vulkan spec gives for that)
    if (d->pixel_coords) {                      // what Vulkan allows of unnormalized coordinates: one level, no repeat, same filter for magnification and minification
        si.unnormalizedCoordinates = VK_TRUE;
        si.minFilter = si.magFilter;
        si.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
        si.minLod = si.maxLod = 0.0f;
        for (int i = 0; i < 3; i++) if ((&si.addressModeU)[i] != VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER) (&si.addressModeU)[i] = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    }
    return si;
}

rn_vk_sampler *rn_vk_sampler_create(rn_vk *vk, const rn_vk_sampler_desc *d) {
    rn_vk_sampler *s = calloc(1, sizeof(*s));
    if (!s) return NULL;
    VkSamplerCreateInfo si = sampler_info(d);
    if (vk->CreateSampler(vk->dev, &si, NULL, &s->s) != VK_SUCCESS) { free(s); return NULL; }
    return s;
}
void rn_vk_sampler_destroy(rn_vk *vk, rn_vk_sampler *s) {
    if (!s) return;
    bindless_release(vk, 1, s->slot);
    if (s->s) vk->DestroySampler(vk->dev, s->s, NULL);
    free(s);
}

static VkDescriptorType desc_type(unsigned kind) {
    switch (kind) {
    case RN_VK_SAMPLED_IMAGE: return VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
    case RN_VK_STORAGE_IMAGE: return VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    case RN_VK_INPUT_ATTACHMENT: return VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT;
    case RN_VK_SAMPLER: case RN_VK_STATIC_SAMPLER: return VK_DESCRIPTOR_TYPE_SAMPLER;
    default: return VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    }
}

// Metal's threadgroup_barrier(mem_flags::mem_threadgroup) arrives as an OpControlBarrier with Workgroup scope and only WorkgroupMemory semantics. Kernels written for Apple's
// and AMD's Metal drivers also rely on it for device memory shared inside the threadgroup (Geekbench's sort_keypoints is a bitonic sort in a device buffer behind such
// barriers); on RDNA3 a store to a buffer by one wave is then not guaranteed to be seen by another wave of the workgroup. A copy of the module is returned in which every
// workgroup barrier also orders UniformMemory (storage buffers), with a new constant for each semantics value that needs it. NULL when nothing changes.
static uint32_t *barrier_uniform_memory(const uint32_t *w, size_t bytes, size_t *out_bytes) {
    const size_t n = bytes / 4;
    if (n < 5 || w[0] != 0x07230203u) return NULL;
    uint32_t bound = w[3];
    if (bound > (1u << 22)) return NULL;
    uint32_t *val = calloc(bound, sizeof(uint32_t)), *ty = calloc(bound, sizeof(uint32_t)), *at = calloc(bound, sizeof(uint32_t));
    uint8_t *isc = calloc(bound, 1);
    uint32_t *out = NULL;
    if (!val || !ty || !at || !isc) goto done;
    for (size_t i = 5; i < n; ) {                                     // 32-bit integer constants: value, type and position
        const uint32_t len = w[i] >> 16, op = w[i] & 0xffff;
        if (!len || i + len > n) goto done;
        if (op == 43 && len == 4 && w[i + 2] < bound) { isc[w[i + 2]] = 1; ty[w[i + 2]] = w[i + 1]; val[w[i + 2]] = w[i + 3]; at[w[i + 2]] = (uint32_t)i; }
        i += len;
    }
    uint32_t newv[16], newid[16], after[16], newty[16]; unsigned nn = 0, changes = 0;
    for (size_t i = 5; i < n; i += w[i] >> 16) {                      // the barriers that need UniformMemory, and the constants they will use
        if ((w[i] & 0xffff) != 224 || (w[i] >> 16) != 4) continue;
        const uint32_t ex = w[i + 1], sem = w[i + 3];
        if (ex >= bound || sem >= bound || !isc[ex] || !isc[sem] || val[ex] != 2) continue;      // execution scope Workgroup
        if ((val[sem] & 0x40) || !(val[sem] & 0x100)) continue;                                   // already has UniformMemory, or orders no shared memory
        const uint32_t want = val[sem] | 0x40;
        unsigned k = 0; while (k < nn && newv[k] != want) k++;
        if (k == nn) { if (nn == 16) continue; newv[nn] = want; newid[nn] = bound++; after[nn] = at[sem] + 4; newty[nn] = ty[sem]; nn++; }
        changes++;
    }
    if (!changes) goto done;
    out = malloc((n + 4 * nn) * 4);
    if (!out) goto done;
    size_t o = 0;
    for (size_t i = 0; i < n; ) {
        const uint32_t len = i < 5 ? 1 : w[i] >> 16;
        memcpy(out + o, w + i, len * 4);
        if (i >= 5 && (w[i] & 0xffff) == 224 && len == 4) {           // retarget the semantics operand
            const uint32_t ex = w[i + 1], sem = w[i + 3];
            if (ex < w[3] && sem < w[3] && isc[ex] && isc[sem] && val[ex] == 2 && !(val[sem] & 0x40) && (val[sem] & 0x100))
                for (unsigned k = 0; k < nn; k++) if (newv[k] == (val[sem] | 0x40)) out[o + 3] = newid[k];
        }
        o += len; i += len;
        for (unsigned k = 0; k < nn; k++) if (after[k] == i) { out[o++] = (4u << 16) | 43; out[o++] = newty[k]; out[o++] = newid[k]; out[o++] = newv[k]; }
    }
    out[3] = bound;
    *out_bytes = o * 4;
done:
    free(val); free(ty); free(at); free(isc);
    return out;
}

// 1 when every image the module samples has an integer sampled type (OpTypeImage with Sampled 1 over an OpTypeInt). Metal filters an integer texture as nearest whatever the sampler
// says; Vulkan leaves linear filtering of an integer format undefined (no SAMPLED_IMAGE_FILTER_LINEAR feature), and RADV returned other texels for Geekbench's path tracer, whose
// constexpr sampler is linear over a texture2d<uint>.
static int spv_samples_only_int_images(const uint32_t *w, size_t bytes) {
    const size_t n = bytes / 4;
    if (n < 5 || w[0] != 0x07230203) return 0;
    const uint32_t bound = w[3];
    if (!bound || bound > (1u << 22)) return 0;
    uint8_t *isint = calloc(bound, 1);
    if (!isint) return 0;
    int nint = 0, nother = 0;
    for (size_t i = 5; i < n; ) {
        const uint32_t op = w[i] & 0xffff, wc = w[i] >> 16;
        if (!wc || i + wc > n) break;
        if (op == 21 && wc >= 4 && w[i + 1] < bound) isint[w[i + 1]] = 1;                     // OpTypeInt
        else if (op == 25 && wc >= 9 && w[i + 7] == 1) {                                       // OpTypeImage ... Sampled 1
            if (w[i + 2] < bound && isint[w[i + 2]]) nint++; else nother++;
        }
        i += wc;
    }
    free(isint);
    return nint && !nother;
}

static int variant_room(rn_vk_compute *c) {
    if (c->nvariants < c->cvariants) return 1;
    const unsigned n = c->cvariants ? c->cvariants * 2 : 8;
    struct rn_variant *v = realloc(c->variants, n * sizeof(*v));
    if (!v) return 0;
    memset(v + c->cvariants, 0, (n - c->cvariants) * sizeof(*v));
    c->variants = v; c->cvariants = n;
    return 1;
}

// ---------------------------------------------------------------------------------------------------------------------------------------- bindless set
// A Metal argument buffer holds a texture or sampler as a 64-bit handle (gpuResourceID). The translator reads it as an index into set 2: binding 0 an array of sampled images (131072
// slots), binding 1 an array of samplers (2048), the handle's low bits masked with the count minus one. This is that set: one for the process, filled when a texture or a sampler is
// first put into an argument buffer (rn_vk_bindless_*_slot), updated while in use (update after bind, partially bound). Slot 0 is the null handle and is never given out.
#define RN_BL_IMAGES 131072u
#define RN_BL_SAMPLERS 2048u
static pthread_mutex_t g_bl_mu = PTHREAD_MUTEX_INITIALIZER;
static int bindless_init(rn_vk *vk) {
    if (vk->bset) return 1;
    if (!vk->bindless) return 0;
    VkDescriptorBindingFlagsEXT fl[2] = {VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT_EXT | VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT_EXT | VK_DESCRIPTOR_BINDING_UPDATE_UNUSED_WHILE_PENDING_BIT_EXT,
                                         VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT_EXT | VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT_EXT | VK_DESCRIPTOR_BINDING_UPDATE_UNUSED_WHILE_PENDING_BIT_EXT};
    VkDescriptorSetLayoutBindingFlagsCreateInfoEXT bf = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO_EXT, .bindingCount = 2, .pBindingFlags = fl};
    VkDescriptorSetLayoutBinding b[2] = {{.binding = 0, .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, .descriptorCount = RN_BL_IMAGES, .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT},
                                         {.binding = 1, .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER, .descriptorCount = RN_BL_SAMPLERS, .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT}};
    VkDescriptorSetLayoutCreateInfo dsl = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .pNext = &bf, .flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_UPDATE_AFTER_BIND_POOL_BIT_EXT, .bindingCount = 2, .pBindings = b};
    if (vk->CreateDescriptorSetLayout(vk->dev, &dsl, NULL, &vk->bdsl) != VK_SUCCESS) return 0;
    VkDescriptorSetLayoutCreateInfo empty = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    if (vk->CreateDescriptorSetLayout(vk->dev, &empty, NULL, &vk->edsl) != VK_SUCCESS) return 0;
    VkDescriptorPoolSize ps[2] = {{VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, RN_BL_IMAGES}, {VK_DESCRIPTOR_TYPE_SAMPLER, RN_BL_SAMPLERS}};
    VkDescriptorPoolCreateInfo dpi = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .flags = VK_DESCRIPTOR_POOL_CREATE_UPDATE_AFTER_BIND_BIT_EXT, .maxSets = 1, .poolSizeCount = 2, .pPoolSizes = ps};
    if (vk->CreateDescriptorPool(vk->dev, &dpi, NULL, &vk->bpool) != VK_SUCCESS) return 0;
    VkDescriptorSetAllocateInfo dsa = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool = vk->bpool, .descriptorSetCount = 1, .pSetLayouts = &vk->bdsl};
    if (vk->AllocateDescriptorSets(vk->dev, &dsa, &vk->bset) != VK_SUCCESS) { vk->bset = VK_NULL_HANDLE; return 0; }
    vk->bnext[0] = vk->bnext[1] = 1;
    return 1;
}
static uint32_t bindless_alloc(rn_vk *vk, int kind) {
    const uint32_t cap = kind ? RN_BL_SAMPLERS : RN_BL_IMAGES;
    if (vk->bfreeN[kind]) return vk->bfree[kind][--vk->bfreeN[kind]];
    return vk->bnext[kind] < cap ? vk->bnext[kind]++ : 0;
}
static void bindless_release(rn_vk *vk, int kind, uint32_t slot) {
    if (!slot) return;
    pthread_mutex_lock(&g_bl_mu);
    if (vk->bfreeN[kind] == vk->bfreeCap[kind]) {
        const uint32_t n = vk->bfreeCap[kind] ? vk->bfreeCap[kind] * 2 : 256;
        uint32_t *f = realloc(vk->bfree[kind], n * sizeof(*f));
        if (f) { vk->bfree[kind] = f; vk->bfreeCap[kind] = n; }
    }
    if (vk->bfreeN[kind] < vk->bfreeCap[kind]) vk->bfree[kind][vk->bfreeN[kind]++] = slot;
    pthread_mutex_unlock(&g_bl_mu);
}
uint32_t rn_vk_bindless_image_slot(rn_vk *vk, rn_vk_image *im) {
    if (!vk || !im || !im->view) return 0;
    pthread_mutex_lock(&g_bl_mu);
    uint32_t slot = im->bslot;
    if (!slot && bindless_init(vk) && (slot = bindless_alloc(vk, 0))) {
        VkDescriptorImageInfo ii = {.imageView = im->view, .imageLayout = VK_IMAGE_LAYOUT_GENERAL};
        VkWriteDescriptorSet w = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = vk->bset, .dstBinding = 0, .dstArrayElement = slot, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, .pImageInfo = &ii};
        vk->UpdateDescriptorSets(vk->dev, 1, &w, 0, NULL);
        im->bslot = slot;
    }
    pthread_mutex_unlock(&g_bl_mu);
    return slot;
}
uint32_t rn_vk_bindless_sampler_slot(rn_vk *vk, rn_vk_sampler *s) {
    if (!vk || !s) return 0;
    pthread_mutex_lock(&g_bl_mu);
    uint32_t slot = s->slot;
    if (!slot && bindless_init(vk) && (slot = bindless_alloc(vk, 1))) {
        VkDescriptorImageInfo ii = {.sampler = s->s};
        VkWriteDescriptorSet w = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = vk->bset, .dstBinding = 1, .dstArrayElement = slot, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER, .pImageInfo = &ii};
        vk->UpdateDescriptorSets(vk->dev, 1, &w, 0, NULL);
        s->slot = slot;
    }
    pthread_mutex_unlock(&g_bl_mu);
    return slot;
}
// The images a dispatch reaches through argument buffers: the caller names them before the dispatch, which makes them current on the card like the ones it binds and forgets them.
#define RN_BL_USE_MAX 64
static __thread rn_vk_image *g_bl_use[RN_BL_USE_MAX];
static __thread unsigned g_bl_use_n;
void rn_vk_bindless_use_image(rn_vk_image *im) { if (im && g_bl_use_n < RN_BL_USE_MAX) g_bl_use[g_bl_use_n++] = im; }
// the set numbers and bindings a SPIR-V module declares in set 2: 0 none, else 1 + the highest binding
static __attribute__((noinline)) unsigned spv_set2_bindings(const uint32_t *w, size_t bytes) {
    const size_t n = bytes / 4;
    if (n < 5) return 0;
    const uint32_t bound = w[3];
    if (bound > (1u << 22)) return 0;
    uint8_t *in2 = calloc(bound ? bound : 1, 1);
    uint32_t *bind = calloc(bound ? bound : 1, 4);
    if (!in2 || !bind) { free(in2); free(bind); return 0; }
    for (size_t i = 5; i < n; ) {
        const uint32_t op = w[i] & 0xffff, wc = w[i] >> 16;
        if (!wc || i + wc > n) break;
        if (op == 71 && wc >= 4 && w[i + 1] < bound) { if (w[i + 2] == 34 && w[i + 3] == 2) in2[w[i + 1]] = 1; else if (w[i + 2] == 33) bind[w[i + 1]] = w[i + 3] + 1; }   // OpDecorate DescriptorSet / Binding
        i += wc;
    }
    unsigned top = 0;
    for (uint32_t id = 0; id < bound; id++) if (in2[id] && bind[id] > top) top = bind[id];
    free(in2); free(bind);
    return top;
}
// The binding number of a descriptor with its array element in the high half (rn_vk_binding.element), as the pipelines keep it for fill_writes.
static unsigned bind_pack(const rn_vk_binding *b) { return (b->binding & 0xFFFF) | b->element << 16; }

rn_vk_compute *rn_vk_compute_create(rn_vk *vk, const uint32_t *spirv, size_t bytes, unsigned nbind, const rn_vk_binding *binds, unsigned push_bytes, int specialize_local_size) {
    if (nbind == 0 || nbind > RN_VK_MAX_BINDINGS) return NULL;
    rn_vk_compute *c = calloc(1, sizeof(*c));
    if (!c) return NULL;
    c->nbind = nbind; c->push = push_bytes; c->spec = specialize_local_size != 0; c->dyn = specialize_local_size == 2;
    size_t pbytes = 0;
    uint32_t *patched = barrier_uniform_memory(spirv, bytes, &pbytes);
    VkShaderModuleCreateInfo smi = {.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = patched ? pbytes : bytes, .pCode = patched ? patched : spirv};
    const VkResult smr = vk->CreateShaderModule(vk->dev, &smi, NULL, &c->sm);
    free(patched);
    if (smr != VK_SUCCESS) goto fail;
    const int int_only = spv_samples_only_int_images(spirv, bytes);
    VkDescriptorSetLayoutBinding b[RN_VK_MAX_BINDINGS];
    unsigned nb = 0;
    VkDescriptorPoolSize ps[4] = {{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 0}, {VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 0}, {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 0}, {VK_DESCRIPTOR_TYPE_SAMPLER, 0}};
    for (unsigned i = 0; i < nbind; i++) {
        c->binds[i] = bind_pack(&binds[i]);
        c->kinds[i] = binds[i].kind;
        const VkDescriptorType t = desc_type(binds[i].kind);
        if (!binds[i].element) b[nb++] = (VkDescriptorSetLayoutBinding){.binding = binds[i].binding, .descriptorType = t, .descriptorCount = binds[i].count > 1 ? binds[i].count : 1, .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT};
        for (int k = 0; k < 4; k++) if (ps[k].type == t) ps[k].descriptorCount++;
        if (binds[i].kind == RN_VK_STATIC_SAMPLER) {
            if (!binds[i].sampler) goto fail;
            VkSamplerCreateInfo si = sampler_info(binds[i].sampler);
            if (int_only) { si.minFilter = si.magFilter = VK_FILTER_NEAREST; si.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST; }
            if (vk->CreateSampler(vk->dev, &si, NULL, &c->statics[i]) != VK_SUCCESS) goto fail;
        }
    }
    VkDescriptorSetLayoutCreateInfo dsl = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = nb, .pBindings = b};
    if (vk->CreateDescriptorSetLayout(vk->dev, &dsl, NULL, &c->dsl) != VK_SUCCESS) goto fail;
    VkPushConstantRange pcr = {.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT, .offset = 0, .size = push_bytes};
    // a module that indexes the global set of sampled images and samplers (argument buffers with textures) gets it as set 2 of its layout
    VkDescriptorSetLayout sets[3] = {c->dsl, VK_NULL_HANDLE, VK_NULL_HANDLE};
    const unsigned s2 = spv_set2_bindings(spirv, bytes);
    if (s2) {
        pthread_mutex_lock(&g_bl_mu);
        const int ok = s2 <= 2 && bindless_init(vk);
        pthread_mutex_unlock(&g_bl_mu);
        if (!ok) { if (rn_log) rn_log("rn_vk: the module uses %u bindings of set 2 (images and samplers of argument buffers) and %s", s2, vk->bindless ? "only the first two are supported" : "the device has no descriptor indexing"); goto fail; }
        sets[1] = vk->edsl; sets[2] = vk->bdsl;
        c->bindless = 1;
    }
    VkPipelineLayoutCreateInfo plci = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = s2 ? 3 : 1, .pSetLayouts = sets, .pushConstantRangeCount = push_bytes ? 1 : 0, .pPushConstantRanges = &pcr};
    if (vk->CreatePipelineLayout(vk->dev, &plci, NULL, &c->pl) != VK_SUCCESS) goto fail;
    VkDescriptorPoolSize used[4];
    uint32_t nps = 0;
    for (int k = 0; k < 4; k++) if (ps[k].descriptorCount) used[nps++] = ps[k];
    VkDescriptorPoolCreateInfo dpi = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = 1, .poolSizeCount = nps, .pPoolSizes = used};
    if (vk->CreateDescriptorPool(vk->dev, &dpi, NULL, &c->dp) != VK_SUCCESS) goto fail;
    VkDescriptorSetAllocateInfo dsa = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool = c->dp, .descriptorSetCount = 1, .pSetLayouts = &c->dsl};
    if (vk->AllocateDescriptorSets(vk->dev, &dsa, &c->ds) != VK_SUCCESS) goto fail;
    if (vk->ssc) {      // RN_W32=a,b: modules whose SPIR-V holds one of these names (an OpName) run in wave32
        const char *w = getenv("RN_W32");
        while (w && *w) {
            const char *e = strchr(w, ','); const size_t n = e ? (size_t)(e - w) : strlen(w);
            if (n && memmem(spirv, bytes, w, n)) { c->w32 = 1; break; }
            w = e ? e + 1 : NULL;
        }
    }
    // the pipeline of the module's own local size is built now so that a module RADV refuses is found at creation, not at the first dispatch
    uint32_t own[3] = {1, 1, 1};
    if (!c->spec) {
        if (!variant_room(c)) goto fail;
        VkComputePipelineCreateInfo cpi = {.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
                                           .stage = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = c->sm, .pName = "main"},
                                           .layout = c->pl};
        VkPipelineShaderStageRequiredSubgroupSizeCreateInfoEXT rss = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_REQUIRED_SUBGROUP_SIZE_CREATE_INFO_EXT, .requiredSubgroupSize = 32};
        if (c->w32) cpi.stage.pNext = &rss;
        if (vk->CreateComputePipelines(vk->dev, vk->pcache, 1, &cpi, NULL, &c->variants[0].pipe) != VK_SUCCESS) goto fail;
        pipecache_note(vk);
        memcpy(c->variants[0].l, own, sizeof(own));
        c->nvariants = 1;
    }
    return c;
fail:
    rn_vk_compute_destroy(vk, c);
    return NULL;
}
unsigned rn_vk_compute_binding_count(const rn_vk_compute *c) { return c->nbind; }

// The pipeline for a local size (specialization constants 0, 1, 2), made on first use.
static VkPipeline pipeline_for(rn_vk *vk, rn_vk_compute *c, const uint32_t l[3]) {
    for (unsigned i = 0; i < c->nvariants; i++) {
        if (!c->spec) return c->variants[0].pipe;
        if (!memcmp(c->variants[i].l, l, 12)) return c->variants[i].pipe;
    }
    if (!variant_room(c)) return VK_NULL_HANDLE;
    VkSpecializationMapEntry entries[3] = {{0, 0, 4}, {1, 4, 4}, {2, 8, 4}};
    uint32_t data[3] = {l[0], l[1], l[2]};
    VkSpecializationInfo si = {.mapEntryCount = 3, .pMapEntries = entries, .dataSize = sizeof(data), .pData = data};
    VkComputePipelineCreateInfo cpi = {.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
                                       .stage = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = c->sm, .pName = "main", .pSpecializationInfo = &si},
                                       .layout = c->pl};
    VkPipelineShaderStageRequiredSubgroupSizeCreateInfoEXT rss = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_REQUIRED_SUBGROUP_SIZE_CREATE_INFO_EXT, .requiredSubgroupSize = 32};
    if (c->w32) cpi.stage.pNext = &rss;
    VkPipeline p;
    const VkResult r = vk->CreateComputePipelines(vk->dev, vk->pcache, 1, &cpi, NULL, &p);
    if (r != VK_SUCCESS) { static int n; if (rn_log && n++ < 20) rn_log("rn_vk: compute pipeline for local size %u x %u x %u failed (VkResult %d)", l[0], l[1], l[2], (int)r); return VK_NULL_HANDLE; }
    pipecache_note(vk);
    memcpy(c->variants[c->nvariants].l, l, 12);
    c->variants[c->nvariants].pipe = p;
    c->nvariants++;
    return p;
}

void rn_vk_compute_destroy(rn_vk *vk, rn_vk_compute *c) {
    if (!c) return;
    for (unsigned i = 0; i < c->nbind; i++) if (c->statics[i]) vk->DestroySampler(vk->dev, c->statics[i], NULL);
    if (c->dp) vk->DestroyDescriptorPool(vk->dev, c->dp, NULL);
    for (unsigned i = 0; i < c->nvariants; i++) if (c->variants[i].pipe) vk->DestroyPipeline(vk->dev, c->variants[i].pipe, NULL);
    if (c->pl) vk->DestroyPipelineLayout(vk->dev, c->pl, NULL);
    if (c->dsl) vk->DestroyDescriptorSetLayout(vk->dev, c->dsl, NULL);
    if (c->sm) vk->DestroyShaderModule(vk->dev, c->sm, NULL);
    free(c->variants);
    free(c);
}

uint64_t rn_vk_storage_offset_alignment(const rn_vk *vk) { return vk->storageAlign; }

// ---------------------------------------------------------------------------------------------------------------------------------------- images

unsigned rn_vk_format_texel_bytes(int f) {
    switch (f) {
    case RN_VK_R8: case RN_VK_A8: case RN_VK_R8U: case RN_VK_R8I: case RN_VK_R8S: return 1;
    case RN_VK_RG8: case RN_VK_R16F: case RN_VK_R16: case RN_VK_R16U: case RN_VK_R16I: case RN_VK_R16S: case RN_VK_RG8U: case RN_VK_RG8I: case RN_VK_RG8S: return 2;
    case RN_VK_RGBA8: case RN_VK_BGRA8: case RN_VK_RGBA8_SRGB: case RN_VK_BGRA8_SRGB: case RN_VK_RGB10A2: case RN_VK_BGR10A2: case RN_VK_RG16F: case RN_VK_RG16: case RN_VK_R32F: case RN_VK_R32U: case RN_VK_R32I: case RN_VK_RGBA8U: case RN_VK_RG16U: case RN_VK_RG16I: case RN_VK_RG16S: case RN_VK_RGBA8I: case RN_VK_RGBA8S: case RN_VK_RGB10A2U: case RN_VK_RG11B10F: return 4;
    case RN_VK_RGBA16F: case RN_VK_RG32F: case RN_VK_RGBA16: case RN_VK_RG32U: case RN_VK_RG32I: case RN_VK_RGBA16U: case RN_VK_RGBA16I: case RN_VK_RGBA16S: return 8;
    case RN_VK_RGBA32F: case RN_VK_RGBA32U: case RN_VK_RGBA32I: return 16;
    default: return 0;
    }
}
static VkFormat vk_format(int f) {
    switch (f) {
    case RN_VK_RGBA8: return VK_FORMAT_R8G8B8A8_UNORM;
    case RN_VK_BGRA8: return VK_FORMAT_B8G8R8A8_UNORM;
    case RN_VK_RGBA8_SRGB: return VK_FORMAT_R8G8B8A8_SRGB;
    case RN_VK_RGB10A2: return VK_FORMAT_A2B10G10R10_UNORM_PACK32;
    case RN_VK_BGR10A2: return VK_FORMAT_A2R10G10B10_UNORM_PACK32;
    case RN_VK_RG16F: return VK_FORMAT_R16G16_SFLOAT;
    case RN_VK_R16: return VK_FORMAT_R16_UNORM;
    case RN_VK_RG16: return VK_FORMAT_R16G16_UNORM;
    case RN_VK_RGBA16: return VK_FORMAT_R16G16B16A16_UNORM;
    case RN_VK_BGRA8_SRGB: return VK_FORMAT_B8G8R8A8_SRGB;
    case RN_VK_R8: case RN_VK_A8: return VK_FORMAT_R8_UNORM;
    case RN_VK_RG8: return VK_FORMAT_R8G8_UNORM;
    case RN_VK_R16F: return VK_FORMAT_R16_SFLOAT;
    case RN_VK_RGBA16F: return VK_FORMAT_R16G16B16A16_SFLOAT;
    case RN_VK_R32F: return VK_FORMAT_R32_SFLOAT;
    case RN_VK_RG32F: return VK_FORMAT_R32G32_SFLOAT;
    case RN_VK_RGBA32F: return VK_FORMAT_R32G32B32A32_SFLOAT;
    case RN_VK_R32U: return VK_FORMAT_R32_UINT;
    case RN_VK_R32I: return VK_FORMAT_R32_SINT;
    case RN_VK_RGBA8U: return VK_FORMAT_R8G8B8A8_UINT;
    case RN_VK_RG16U: return VK_FORMAT_R16G16_UINT;
    case RN_VK_RGBA32U: return VK_FORMAT_R32G32B32A32_UINT;
    case RN_VK_R8U: return VK_FORMAT_R8_UINT;
    case RN_VK_R8I: return VK_FORMAT_R8_SINT;
    case RN_VK_R8S: return VK_FORMAT_R8_SNORM;
    case RN_VK_R16U: return VK_FORMAT_R16_UINT;
    case RN_VK_R16I: return VK_FORMAT_R16_SINT;
    case RN_VK_R16S: return VK_FORMAT_R16_SNORM;
    case RN_VK_RG8U: return VK_FORMAT_R8G8_UINT;
    case RN_VK_RG8I: return VK_FORMAT_R8G8_SINT;
    case RN_VK_RG8S: return VK_FORMAT_R8G8_SNORM;
    case RN_VK_RG16I: return VK_FORMAT_R16G16_SINT;
    case RN_VK_RG16S: return VK_FORMAT_R16G16_SNORM;
    case RN_VK_RGBA8I: return VK_FORMAT_R8G8B8A8_SINT;
    case RN_VK_RGBA8S: return VK_FORMAT_R8G8B8A8_SNORM;
    case RN_VK_RGB10A2U: return VK_FORMAT_A2B10G10R10_UINT_PACK32;
    case RN_VK_RG11B10F: return VK_FORMAT_B10G11R11_UFLOAT_PACK32;
    case RN_VK_RG32U: return VK_FORMAT_R32G32_UINT;
    case RN_VK_RG32I: return VK_FORMAT_R32G32_SINT;
    case RN_VK_RGBA16U: return VK_FORMAT_R16G16B16A16_UINT;
    case RN_VK_RGBA16I: return VK_FORMAT_R16G16B16A16_SINT;
    case RN_VK_RGBA16S: return VK_FORMAT_R16G16B16A16_SNORM;
    case RN_VK_RGBA32I: return VK_FORMAT_R32G32B32A32_SINT;
    default: return VK_FORMAT_UNDEFINED;
    }
}

// Freed device images are kept for reuse by (format, size): a compositor makes and frees window-sized textures all the time during an animation, and each is an image, its memory and a host copy
// (kernel objects and a mapping) plus a zeroing. A reused image comes back zeroed in its host copy and is uploaded again before its first use, like a new one.
#define RN_IMG_POOL_MAX 48
#define RN_IMG_POOL_BYTES (192ull << 20)
static struct rn_vk_image *g_img_pool[RN_IMG_POOL_MAX]; static unsigned g_img_pool_n; static unsigned long long g_img_pool_bytes;
static pthread_mutex_t g_img_pool_lock = PTHREAD_MUTEX_INITIALIZER;
uint64_t rn_vk_imgstat[3];                                     // reused, made, kept on free; read by the commit statistics
// Experiment switches, read once: /Users/Shared/rednavi-nopool (no image reuse) and /Users/Shared/rednavi-passsubmit (every render pass submitted and waited for on its own).
static int rn_switch(int *v, const char *path) { if (*v < 0) *v = access(path, F_OK) == 0; return *v; }
static int g_sw_nopool = -1, g_sw_passsubmit = -1;
static int image_pool_drain(rn_vk *vk);
// Device memory of destroyed images, kept for the next image that fits (2026-12-06: WindowServer's main thread spent 6% of a 12 s animation in radv_alloc_memory, and the pool of whole
// images only helps when a size comes back exactly, which a window that changes size every frame never does). Sizes are rounded up to 1/8 of their power of two so that neighbouring
// sizes share memory. Bounded in count and bytes; image_pool_drain gives it all back when the device runs out of memory. Off with /Users/Shared/rednavi-nomempool.
#define RN_MEM_POOL_MAX 24
#define RN_MEM_POOL_BYTES (768ull << 20)
static struct { VkDeviceMemory mem; VkDeviceSize size; uint32_t type; } g_mem_pool[RN_MEM_POOL_MAX]; static unsigned g_mem_pool_n; static unsigned long long g_mem_pool_bytes;
static pthread_mutex_t g_mem_pool_lock = PTHREAD_MUTEX_INITIALIZER;
static int g_sw_nomempool = -1;
static VkDeviceSize mem_bucket(VkDeviceSize n) {
    if (n < (1u << 16)) return n;
    VkDeviceSize p = 1; while (p * 2 <= n) p *= 2;
    const VkDeviceSize step = p / 8;
    return (n + step - 1) / step * step;
}
static VkResult image_mem_alloc(rn_vk *vk, VkDeviceSize need, uint32_t type, VkDeviceMemory *out, VkDeviceSize *got) {
    const VkDeviceSize want = rn_switch(&g_sw_nomempool, "/Users/Shared/rednavi-nomempool") ? need : mem_bucket(need);
    pthread_mutex_lock(&g_mem_pool_lock);
    for (unsigned i = 0; i < g_mem_pool_n; i++) {
        if (g_mem_pool[i].type == type && g_mem_pool[i].size >= need && g_mem_pool[i].size <= want + want / 8) {
            *out = g_mem_pool[i].mem; *got = g_mem_pool[i].size; g_mem_pool_bytes -= g_mem_pool[i].size;
            g_mem_pool[i] = g_mem_pool[--g_mem_pool_n];
            pthread_mutex_unlock(&g_mem_pool_lock);
            return VK_SUCCESS;
        }
    }
    pthread_mutex_unlock(&g_mem_pool_lock);
    VkMemoryAllocateInfo mai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = want, .memoryTypeIndex = type};
    VkResult r = vk->AllocateMemory(vk->dev, &mai, NULL, out);
    if (r == VK_ERROR_OUT_OF_DEVICE_MEMORY && image_pool_drain(vk)) r = vk->AllocateMemory(vk->dev, &mai, NULL, out);
    *got = want;
    return r;
}
// Takes the memory of a destroyed image (true) or lets the caller free it (false).
static int image_mem_keep(rn_vk *vk, VkDeviceMemory mem, VkDeviceSize size, uint32_t type) {
    if (rn_switch(&g_sw_nomempool, "/Users/Shared/rednavi-nomempool") || !size) return 0;
    VkDeviceMemory evict = VK_NULL_HANDLE;
    pthread_mutex_lock(&g_mem_pool_lock);
    if (g_mem_pool_n == RN_MEM_POOL_MAX || g_mem_pool_bytes + size > RN_MEM_POOL_BYTES) {
        if (!g_mem_pool_n) { pthread_mutex_unlock(&g_mem_pool_lock); return 0; }
        evict = g_mem_pool[0].mem; g_mem_pool_bytes -= g_mem_pool[0].size;     // the oldest goes
        memmove(&g_mem_pool[0], &g_mem_pool[1], (g_mem_pool_n - 1) * sizeof(g_mem_pool[0])); g_mem_pool_n--;
    }
    g_mem_pool[g_mem_pool_n].mem = mem; g_mem_pool[g_mem_pool_n].size = size; g_mem_pool[g_mem_pool_n].type = type; g_mem_pool_n++; g_mem_pool_bytes += size;
    pthread_mutex_unlock(&g_mem_pool_lock);
    if (evict) vk->FreeMemory(vk->dev, evict, NULL);
    return 1;
}
static void image_mem_drain(rn_vk *vk) {
    pthread_mutex_lock(&g_mem_pool_lock);
    unsigned n = g_mem_pool_n; VkDeviceMemory all[RN_MEM_POOL_MAX];
    for (unsigned i = 0; i < n; i++) all[i] = g_mem_pool[i].mem;
    g_mem_pool_n = 0; g_mem_pool_bytes = 0;
    pthread_mutex_unlock(&g_mem_pool_lock);
    for (unsigned i = 0; i < n; i++) vk->FreeMemory(vk->dev, all[i], NULL);
}
static rn_vk_image *image_pool_take(int format, uint32_t w, uint32_t h, uint32_t d, int array, uint32_t levels) {
    rn_vk_image *hit = NULL;
    if (rn_switch(&g_sw_nopool, "/Users/Shared/rednavi-nopool")) return NULL;
    pthread_mutex_lock(&g_img_pool_lock);
    for (unsigned i = 0; i < g_img_pool_n; i++) {
        rn_vk_image *c = g_img_pool[i];
        if (c->rnfmt == format && c->w == w && c->h == h && c->d == d && c->array == array && c->levels == levels) { hit = c; g_img_pool[i] = g_img_pool[--g_img_pool_n]; g_img_pool_bytes -= c->hbytes; break; }
    }
    pthread_mutex_unlock(&g_img_pool_lock);
    if (hit) {
        hit->unzeroed = 1;
        hit->dirty = 1; hit->gpudirty = 0; hit->pending = 0;
        __atomic_fetch_add(&rn_vk_imgstat[0], 1, __ATOMIC_RELAXED);
    }
    return hit;
}
// An allocation that failed for lack of device memory is tried once more after the idle images kept for reuse are freed: they are the only memory this process can give back at once.
static void image_really_destroy(rn_vk *vk, rn_vk_image *im);
static int (*g_oom_drain)(rn_vk *);
void rn_vk_set_oom_drain(int (*fn)(rn_vk *)) { g_oom_drain = fn; }
void rn_vk_image_destroy_direct(rn_vk *vk, rn_vk_image *im) {
    if (!im) return;
    if (im->base) {
        if (im->view0 && im->view0 != im->view) vk->DestroyImageView(vk->dev, im->view0, NULL);
        if (im->view) vk->DestroyImageView(vk->dev, im->view, NULL);
        free(im);
        return;
    }
    if (im->pending) { rn_vk_image_destroy(vk, im); return; }
    bindless_release(vk, 0, im->bslot); im->bslot = 0;
    if (im->storeProxy) { rn_vk_image_destroy_direct(vk, im->storeProxy); im->storeProxy = NULL; }
    if (im->view0 && im->view0 != im->view) vk->DestroyImageView(vk->dev, im->view0, NULL);
    if (im->view) vk->DestroyImageView(vk->dev, im->view, NULL);
    if (im->over) { vk->DestroyBuffer(vk->dev, im->over->buf, NULL); free(im->over); }
    if (im->img) vk->DestroyImage(vk->dev, im->img, NULL);
    if (im->mem) vk->FreeMemory(vk->dev, im->mem, NULL);
    if (im->stage) rn_vk_buffer_destroy_direct(vk, im->stage);
    free(im->rec); free(im->sub); free(im->aft);
    free(im);
}
static int image_pool_drain(rn_vk *vk) {
    int ext = g_oom_drain ? g_oom_drain(vk) : 0;
    pthread_mutex_lock(&g_img_pool_lock);
    unsigned n = g_img_pool_n; rn_vk_image *all[RN_IMG_POOL_MAX];
    memcpy(all, g_img_pool, n * sizeof(*all)); g_img_pool_n = 0; g_img_pool_bytes = 0;
    pthread_mutex_unlock(&g_img_pool_lock);
    for (unsigned i = 0; i < n; i++) rn_vk_image_destroy_direct(vk, all[i]);
    unsigned nm; pthread_mutex_lock(&g_mem_pool_lock); nm = g_mem_pool_n; pthread_mutex_unlock(&g_mem_pool_lock); image_mem_drain(vk); n += nm;
    // The small buffers kept for reuse are host memory the kext counts against its budget too.
    pthread_mutex_lock(&g_buf_cache_lock);
    unsigned nb = g_buf_cache_n; rn_vk_buffer **bufs = nb ? malloc(nb * sizeof(*bufs)) : NULL;
    if (bufs) { memcpy(bufs, g_buf_cache, nb * sizeof(*bufs)); g_buf_cache_n = 0; } else nb = 0;
    pthread_mutex_unlock(&g_buf_cache_lock);
    for (unsigned i = 0; i < nb; i++) {
        if (bufs[i]->buf) vk->DestroyBuffer(vk->dev, bufs[i]->buf, NULL);
        if (bufs[i]->mem) vk->FreeMemory(vk->dev, bufs[i]->mem, NULL);
        free(bufs[i]);
    }
    free(bufs);
    pthread_mutex_lock(&g_big_cache_lock);
    unsigned nbig = g_big_cache_n; rn_vk_buffer *big[RN_BIG_CACHE_SLOTS];
    memcpy(big, g_big_cache, nbig * sizeof(*big)); g_big_cache_n = 0; g_big_cache_bytes = 0;
    pthread_mutex_unlock(&g_big_cache_lock);
    for (unsigned i = 0; i < nbig; i++) { if (big[i]->buf) vk->DestroyBuffer(vk->dev, big[i]->buf, NULL); if (big[i]->mem) vk->FreeMemory(vk->dev, big[i]->mem, NULL); free(big[i]); }
    return n != 0 || nb != 0 || nbig != 0 || ext != 0;
}
rn_vk_image *rn_vk_image_create(rn_vk *vk, int format, uint32_t w, uint32_t h) { return rn_vk_image_create3d(vk, format, w, h, 1); }
static __thread const char *g_image_err = "";
static __thread char g_image_buf[192];
const char *rn_vk_image_last_error(void) { return g_image_err; }
rn_vk_image *rn_vk_image_create3d(rn_vk *vk, int format, uint32_t w, uint32_t h, uint32_t d) { return rn_vk_image_create_layers(vk, format, w, h, d, 0); }
rn_vk_image *rn_vk_image_create_layers(rn_vk *vk, int format, uint32_t w, uint32_t h, uint32_t d, int array) { return rn_vk_image_create_mips(vk, format, w, h, d, array, 1); }
rn_vk_image *rn_vk_image_create_mips(rn_vk *vk, int format, uint32_t w, uint32_t h, uint32_t d, int array, uint32_t levels) {
    const unsigned texel = rn_vk_format_texel_bytes(format);
    g_image_err = "bad size or format";
    if (!texel || !w || !h || !d) return NULL;
    array = array != 0;
    {   uint32_t m = w > h ? w : h; if (!array && d > m) m = d;
        uint32_t most = 1; while (m >>= 1) most++;
        if (levels < 1) levels = 1;
        if (levels > most) levels = most; }
    { rn_vk_image *re = image_pool_take(format, w, h, d, array, levels); if (re) return re; }
    __atomic_fetch_add(&rn_vk_imgstat[1], 1, __ATOMIC_RELAXED);
    rn_vk_image *im = calloc(1, sizeof(*im));
    if (!im) return NULL;
    im->vk = vk; im->fmt = vk_format(format); im->rnfmt = format; im->w = w; im->h = h; im->d = d; im->array = array; im->texel = texel; im->levels = levels; im->hbytes = all_levels_bytes(im);
    VkFormatProperties fp;
    vk->GetPhysicalDeviceFormatProperties(vk->pd, im->fmt, &fp);
    const VkFormatFeatureFlags f = fp.optimalTilingFeatures;
    const VkFormatFeatureFlags need = VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | VK_FORMAT_FEATURE_TRANSFER_SRC_BIT | VK_FORMAT_FEATURE_TRANSFER_DST_BIT;
    if ((f & need) != need) { g_image_err = "format features"; goto fail; }
    if (levels > 1 && (f & (VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_BLIT_DST_BIT)) != (VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_BLIT_DST_BIT)) { im->levels = levels = 1; im->hbytes = all_levels_bytes(im); }   // generateMipmaps blits
    im->storage = (f & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT) != 0;
    im->color = d == 1 && (f & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT) != 0;   // a 3D texture is never a render target here
    VkImageCreateInfo ici = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = d > 1 && !array ? VK_IMAGE_TYPE_3D : VK_IMAGE_TYPE_2D, .format = im->fmt, .extent = {w, h, RN_IMG_DEPTH(im)}, .mipLevels = levels, .arrayLayers = RN_IMG_LAYERS(im),
                             .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL, .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED, .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
                                .flags = VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT,
                             .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | (im->storage ? VK_IMAGE_USAGE_STORAGE_BIT : 0) | (im->color ? VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT : 0)};
    if (vk->CreateImage(vk->dev, &ici, NULL, &im->img) != VK_SUCCESS) { g_image_err = "vkCreateImage"; goto fail; }
    VkMemoryRequirements mr;
    vk->GetImageMemoryRequirements(vk->dev, im->img, &mr);
    int mt = -1;
    for (uint32_t i = 0; i < vk->mp.memoryTypeCount; i++)
        if ((mr.memoryTypeBits & (1u << i)) && (vk->mp.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) { mt = (int)i; break; }
    if (mt < 0) { g_image_err = "no device-local memory type"; goto fail; }
    { VkResult ir = image_mem_alloc(vk, mr.size, (uint32_t)mt, &im->mem, &im->memsize);
      if (ir == VK_ERROR_OUT_OF_DEVICE_MEMORY) {   // VRAM refused it (the kext's VRAM ranges are contiguous, a large one can fail while smaller ones still fit): host memory the card reads over PCIe, slower but not a nil texture
          for (uint32_t i = 0; i < vk->mp.memoryTypeCount; i++)
              if ((mr.memoryTypeBits & (1u << i)) && !(vk->mp.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) {
                  ir = image_mem_alloc(vk, mr.size, i, &im->mem, &im->memsize);
                  if (ir == VK_SUCCESS) { mt = (int)i; static _Atomic unsigned said; if (atomic_fetch_add(&said, 1) < 20) fprintf(stderr, "rn_vk: image %ux%u (%llu bytes): VRAM refused it, in host memory\n", w, h, (unsigned long long)mr.size); }
                  break;
              }
      }
      if (ir != VK_SUCCESS) { im->memsize = 0; g_image_err = "vkAllocateMemory of the image (out of device memory?)"; goto fail; }
      im->memtype = (uint32_t)mt; }
    if (vk->BindImageMemory(vk->dev, im->img, im->mem, 0) != VK_SUCCESS) { g_image_err = "vkBindImageMemory"; goto fail; }
    VkImageViewCreateInfo vci = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = im->img, .viewType = array ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : d > 1 ? VK_IMAGE_VIEW_TYPE_3D : VK_IMAGE_VIEW_TYPE_2D, .format = im->fmt,
                                 .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, levels, 0, VK_REMAINING_ARRAY_LAYERS}};
    if (format == RN_VK_A8) {                   // Metal's A8Unorm samples as (0, 0, 0, a); Vulkan has no such format, so the R8 view puts the texel in alpha. Not a render target (an attachment view must not swizzle).
        vci.components = (VkComponentMapping){VK_COMPONENT_SWIZZLE_ZERO, VK_COMPONENT_SWIZZLE_ZERO, VK_COMPONENT_SWIZZLE_ZERO, VK_COMPONENT_SWIZZLE_R};
        im->color = 0;
    }
    if (vk->CreateImageView(vk->dev, &vci, NULL, &im->view) != VK_SUCCESS) { g_image_err = "vkCreateImageView"; goto fail; }
    im->view0 = im->view;
    if (levels > 1) { vci.subresourceRange.levelCount = 1; if (vk->CreateImageView(vk->dev, &vci, NULL, &im->view0) != VK_SUCCESS) { im->view0 = VK_NULL_HANDLE; g_image_err = "vkCreateImageView (level 0)"; goto fail; } }
    im->stage = NULL;
    im->unzeroed = 1;
    im->dirty = 1;                              // the zeroes reach the image at its first use
    return im;
fail:
    rn_vk_image_discard(vk, im);
    return NULL;
}
uint32_t rn_vk_sample_counts(const rn_vk *vk) { return vk ? vk->sampleCounts : 1; }
uint32_t rn_vk_image_samples(rn_vk_image *im) { return im && im->samples > 1 ? im->samples : 1; }
// A multisample image (Metal's 2D multisample texture): rendered into and sampled with a sample index, resolved into a plain image by a render pass, never copied to or from the host
// (Metal does not allow it either). It has a host copy like the others so that the code that keeps copies in step needs no exception for its existence; that copy stays zero and is never
// uploaded (the first use clears the image to zero instead) or read back. Not kept in the reuse pool.
rn_vk_image *rn_vk_image_create_ms(rn_vk *vk, int format, uint32_t w, uint32_t h, uint32_t samples) {
    const unsigned texel = rn_vk_format_texel_bytes(format);
    g_image_err = "bad size, format or sample count";
    if (!texel || !w || !h || samples < 2 || (samples & (samples - 1)) || !(vk->sampleCounts & samples)) return NULL;
    rn_vk_image *im = calloc(1, sizeof(*im));
    if (!im) return NULL;
    im->vk = vk; im->fmt = vk_format(format); im->rnfmt = format; im->w = w; im->h = h; im->d = 1; im->texel = texel; im->levels = 1; im->samples = samples; im->hbytes = all_levels_bytes(im);
    VkFormatProperties fp;
    vk->GetPhysicalDeviceFormatProperties(vk->pd, im->fmt, &fp);
    const VkFormatFeatureFlags need = VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT | VK_FORMAT_FEATURE_TRANSFER_SRC_BIT | VK_FORMAT_FEATURE_TRANSFER_DST_BIT;
    if ((fp.optimalTilingFeatures & need) != need || format == RN_VK_A8) { g_image_err = "format features (multisample)"; goto fail; }
    im->color = 1;
    VkImageCreateInfo ici = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = im->fmt, .extent = {w, h, 1}, .mipLevels = 1, .arrayLayers = 1,
                             .samples = (VkSampleCountFlagBits)samples, .tiling = VK_IMAGE_TILING_OPTIMAL, .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED, .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
                             .flags = VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT,
                             .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT};
    if (vk->CreateImage(vk->dev, &ici, NULL, &im->img) != VK_SUCCESS) { g_image_err = "vkCreateImage (multisample)"; goto fail; }
    VkMemoryRequirements mr;
    vk->GetImageMemoryRequirements(vk->dev, im->img, &mr);
    int mt = -1;
    for (uint32_t i = 0; i < vk->mp.memoryTypeCount; i++)
        if ((mr.memoryTypeBits & (1u << i)) && (vk->mp.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) { mt = (int)i; break; }
    if (mt < 0) { g_image_err = "no device-local memory type"; goto fail; }
    VkMemoryAllocateInfo mai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = mr.size, .memoryTypeIndex = (uint32_t)mt};
    { VkResult ir = vk->AllocateMemory(vk->dev, &mai, NULL, &im->mem);
      if (ir == VK_ERROR_OUT_OF_DEVICE_MEMORY && image_pool_drain(vk)) ir = vk->AllocateMemory(vk->dev, &mai, NULL, &im->mem);
      if (ir != VK_SUCCESS) { g_image_err = "vkAllocateMemory of the image (out of device memory?)"; goto fail; } }
    if (vk->BindImageMemory(vk->dev, im->img, im->mem, 0) != VK_SUCCESS) { g_image_err = "vkBindImageMemory"; goto fail; }
    VkImageViewCreateInfo vci = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = im->img, .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = im->fmt,
                                 .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    if (vk->CreateImageView(vk->dev, &vci, NULL, &im->view) != VK_SUCCESS) { g_image_err = "vkCreateImageView"; goto fail; }
    im->view0 = im->view;
    im->stage = NULL;
    im->unzeroed = 1;
    im->dirty = 1;                              // cleared to zero at its first use (images_in)
    return im;
fail:
    rn_vk_image_discard(vk, im);
    return NULL;
}
// A view of an image with another format of the same texel size and optionally swizzled components: an alias that shares the image, its memory and its host copy with the root
// (state that changes - dirty, initialized - is the root's). The root must outlive its views.
rn_vk_image *rn_vk_image_view(rn_vk *vk, rn_vk_image *base, int format, const unsigned swizzle[4]) {
    return rn_vk_image_view_levels(vk, base, format, swizzle, 0, base->levels ? base->levels : 1);
}
// A view of levels first .. first + count - 1 of the root image: its size is that of level `first`, and its own level l is the root's level first + l (blevel).
rn_vk_image *rn_vk_image_view_slice(rn_vk *vk, rn_vk_image *base, int format, const unsigned swizzle[4], uint32_t first, uint32_t count, uint32_t first_slice, uint32_t slice_count, int as_2d) {
    rn_vk_image *root = base->base ? base->base : base;
    const uint32_t rl = base->levels ? base->levels : 1;
    const uint32_t rlayers = RN_IMG_LAYERS(root);
    const uint32_t b_sl = base->base ? base->bslice : 0;
    const uint32_t b_lc = (base->base && base->blayers) ? base->blayers : rlayers;
    if (!slice_count) slice_count = b_lc;
    if (rn_vk_format_texel_bytes(format) != root->texel || !count || first >= rl || count > rl - first) return NULL;
    if (first_slice >= b_lc || slice_count > b_lc - first_slice) return NULL;
    first += base->base ? base->blevel : 0;
    first_slice += b_sl;
    VkFormatProperties fp;
    const VkFormat vf = vk_format(format);
    vk->GetPhysicalDeviceFormatProperties(vk->pd, vf, &fp);
    if (!(fp.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT)) return NULL;
    rn_vk_image *v = calloc(1, sizeof(*v));
    if (!v) return NULL;
    *v = *root;
    v->storeProxy = NULL;
    v->base = root; v->fmt = vf; v->rnfmt = format; v->view = v->view0 = VK_NULL_HANDLE; v->initialized = v->dirty = 0;
    v->blevel = first; v->levels = count; v->bslice = first_slice; v->blayers = slice_count;
    v->w = lvl_dim(root->w, first); v->h = lvl_dim(root->h, first);
    if (as_2d && slice_count == 1) { v->array = 0; v->d = 1; }
    else if (root->array) { v->d = slice_count; }
    else { v->d = lvl_dim(root->d, first); }
    v->storage = root->storage && (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT) != 0;
    v->color = root->color && (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT) != 0;
    const VkImageViewType vt = (as_2d && slice_count == 1) ? VK_IMAGE_VIEW_TYPE_2D
        : (as_2d == 2) ? VK_IMAGE_VIEW_TYPE_2D_ARRAY
        : root->array ? VK_IMAGE_VIEW_TYPE_2D_ARRAY
        : root->d > 1 ? VK_IMAGE_VIEW_TYPE_3D : VK_IMAGE_VIEW_TYPE_2D;
    VkImageViewCreateInfo vci = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = root->img, .viewType = vt, .format = vf,
                                 .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, first, count, first_slice, slice_count}};
    if (swizzle) vci.components = (VkComponentMapping){swizzle[0], swizzle[1], swizzle[2], swizzle[3]};
    if (format == RN_VK_A8) {
        static const VkComponentSwizzle a8[7] = {VK_COMPONENT_SWIZZLE_ZERO, VK_COMPONENT_SWIZZLE_ZERO, VK_COMPONENT_SWIZZLE_ONE,
                                                 VK_COMPONENT_SWIZZLE_ZERO, VK_COMPONENT_SWIZZLE_ZERO, VK_COMPONENT_SWIZZLE_ZERO, VK_COMPONENT_SWIZZLE_R};
        const VkComponentSwizzle in[4] = {vci.components.r, vci.components.g, vci.components.b, vci.components.a};
        VkComponentSwizzle out[4];
        for (int i = 0; i < 4; i++) out[i] = in[i] == VK_COMPONENT_SWIZZLE_IDENTITY ? (i == 3 ? VK_COMPONENT_SWIZZLE_R : VK_COMPONENT_SWIZZLE_ZERO) : (unsigned)in[i] < 7 ? a8[in[i]] : VK_COMPONENT_SWIZZLE_ZERO;
        vci.components = (VkComponentMapping){out[0], out[1], out[2], out[3]};
        v->color = 0; v->storage = 0;
    }
    if (vk->CreateImageView(vk->dev, &vci, NULL, &v->view) != VK_SUCCESS) { free(v); return NULL; }
    v->view0 = v->view;
    if (count > 1) {
        vci.subresourceRange.levelCount = 1;
        if (vk->CreateImageView(vk->dev, &vci, NULL, &v->view0) != VK_SUCCESS) { vk->DestroyImageView(vk->dev, v->view, NULL); free(v); return NULL; }
    }
    return v;
}
rn_vk_image *rn_vk_image_view_levels(rn_vk *vk, rn_vk_image *base, int format, const unsigned swizzle[4], uint32_t first, uint32_t count) {
    return rn_vk_image_view_slice(vk, base, format, swizzle, first, count, 0, 0, 0);
}
// The swizzle of a texture descriptor (MTLTextureDescriptor.swizzle): only sampling sees it, so `view` (sampling) is remade with the components and `view0` (attachments and
// storage, which must not swizzle) keeps the identity. RenderBox makes its two-channel glyph masks this way (RG8Unorm); ignoring it lost the App Store glyph. A swizzled image is
// not pooled (a reuse would sample through the old swizzle). Returns 0 when the view cannot be made; the image is then unchanged.
int rn_vk_image_set_swizzle(rn_vk *vk, rn_vk_image *im, const unsigned swizzle[4]) {
    if (!im || im->base || !im->view || im->rnfmt == RN_VK_A8) return 0;
    VkImageViewCreateInfo vci = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = im->img, .viewType = im->array ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : im->d > 1 ? VK_IMAGE_VIEW_TYPE_3D : VK_IMAGE_VIEW_TYPE_2D, .format = im->fmt,
                                 .components = {swizzle[0], swizzle[1], swizzle[2], swizzle[3]}, .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, im->levels ? im->levels : 1, 0, VK_REMAINING_ARRAY_LAYERS}};
    VkImageView nv;
    if (vk->CreateImageView(vk->dev, &vci, NULL, &nv) != VK_SUCCESS) return 0;
    if (im->view0 != im->view) vk->DestroyImageView(vk->dev, im->view, NULL);
    im->view = nv; im->swizzled = 1;
    return 1;
}
// An image over host memory the caller owns (an IOSurface's pixels): linear, in the pages the kext wires for the GPU (RN_UC_BO_USERPTR through VK_EXT_external_memory_host), so the GPU
// samples and renders in them and nothing is copied. `pitch` is the surface's bytes per row and must be the one the driver gives the linear image; `bytes` its size. NULL (and
// rn_vk_image_last_error says why): the caller keeps copying.
rn_vk_image *rn_vk_image_from_host(rn_vk *vk, int format, uint32_t w, uint32_t h, void *ptr, size_t pitch, size_t bytes) {
    g_image_err = "bad size or format";
    const unsigned texel = rn_vk_format_texel_bytes(format);
    if (!vk->hostimport) { g_image_err = "no VK_EXT_external_memory_host"; return NULL; }
    if (!texel || !w || !h || !ptr || ((uintptr_t)ptr & 4095) || !bytes) return NULL;
    rn_vk_image *im = calloc(1, sizeof(*im));
    if (!im) return NULL;
    im->vk = vk; im->fmt = vk_format(format); im->rnfmt = format; im->w = w; im->h = h; im->d = 1; im->texel = texel; im->levels = 1; im->hbytes = (size_t)w * h * texel; im->hostmem = 1; im->hostptr = ptr; im->hostpitch = pitch;
    VkFormatProperties fp;
    vk->GetPhysicalDeviceFormatProperties(vk->pd, im->fmt, &fp);
    const VkFormatFeatureFlags f = fp.linearTilingFeatures;
    if (!(f & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT)) { g_image_err = "linear format features"; goto fail; }
    im->storage = (f & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT) != 0;
    im->color = (f & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT) != 0;
    VkImageCreateInfo ici = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = im->fmt, .extent = {w, h, 1}, .mipLevels = 1, .arrayLayers = 1,
                             .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_LINEAR, .initialLayout = VK_IMAGE_LAYOUT_PREINITIALIZED, .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
                             .flags = VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT,
                             .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | (im->color ? VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT : 0) | (im->storage ? VK_IMAGE_USAGE_STORAGE_BIT : 0)};
    if (vk->CreateImage(vk->dev, &ici, NULL, &im->img) != VK_SUCCESS) { g_image_err = "vkCreateImage (linear)"; goto fail; }
    VkImageSubresource sr = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0};
    VkSubresourceLayout sl;
    vk->GetImageSubresourceLayout(vk->dev, im->img, &sr, &sl);
    if (sl.offset != 0 || sl.rowPitch != pitch) { g_image_err = "the surface's row pitch is not the linear image's"; goto fail; }
    VkMemoryRequirements mr;
    vk->GetImageMemoryRequirements(vk->dev, im->img, &mr);
    if (mr.size > bytes) { g_image_err = "the image is larger than the surface"; goto fail; }
    VkMemoryHostPointerPropertiesEXT hp = {.sType = VK_STRUCTURE_TYPE_MEMORY_HOST_POINTER_PROPERTIES_EXT};
    if (vk->GetMemoryHostPointerPropertiesEXT(vk->dev, VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT, ptr, &hp) != VK_SUCCESS) { g_image_err = "vkGetMemoryHostPointerPropertiesEXT"; goto fail; }
    int mt = -1;
    for (uint32_t i = 0; i < vk->mp.memoryTypeCount; i++)
        if ((mr.memoryTypeBits & hp.memoryTypeBits & (1u << i)) && (vk->mp.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)) { mt = (int)i; break; }
    if (mt < 0) { g_image_err = "no memory type for the host pointer"; goto fail; }
    VkImportMemoryHostPointerInfoEXT imp = {.sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT, .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT, .pHostPointer = ptr};
    VkMemoryAllocateInfo mai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .pNext = &imp, .allocationSize = (bytes + 4095) & ~(size_t)4095, .memoryTypeIndex = (uint32_t)mt};
    { VkResult ar = vk->AllocateMemory(vk->dev, &mai, NULL, &im->mem);
      if ((ar == VK_ERROR_OUT_OF_DEVICE_MEMORY || ar == VK_ERROR_OUT_OF_HOST_MEMORY) && image_pool_drain(vk)) ar = vk->AllocateMemory(vk->dev, &mai, NULL, &im->mem);
      if (ar != VK_SUCCESS) { g_image_err = "vkAllocateMemory of the host pointer"; goto fail; } }
    if (vk->BindImageMemory(vk->dev, im->img, im->mem, 0) != VK_SUCCESS) { g_image_err = "vkBindImageMemory (host)"; goto fail; }
    VkImageViewCreateInfo vci = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = im->img, .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = im->fmt,
                                 .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, VK_REMAINING_ARRAY_LAYERS}};
    if (format == RN_VK_A8) { vci.components = (VkComponentMapping){VK_COMPONENT_SWIZZLE_ZERO, VK_COMPONENT_SWIZZLE_ZERO, VK_COMPONENT_SWIZZLE_ZERO, VK_COMPONENT_SWIZZLE_R}; im->color = 0; }
    if (vk->CreateImageView(vk->dev, &vci, NULL, &im->view) != VK_SUCCESS) { g_image_err = "vkCreateImageView (host)"; goto fail; }
    im->view0 = im->view;
    return im;
fail:
    rn_vk_image_discard(vk, im);
    return NULL;
}
int rn_vk_image_is_host(rn_vk_image *im) { return (im->base ? im->base : im)->hostmem; }
size_t rn_vk_image_row_bytes(rn_vk_image *im) { rn_vk_image *r = im->base ? im->base : im; return r->hostmem ? r->hostpitch : (size_t)im->w * im->texel; }
static rn_vk *g_readback_vk;                                    // the device of the last render pass, for the lazy readback below
static void image_readback_now(rn_vk *vk, rn_vk_image *r);
static void bsync(rn_vk *vk);
static void batch_lock(void);
static int batch_flush(rn_vk *vk);
static void batch_unlock(void);
void *rn_vk_image_staging(rn_vk_image *im) {
    rn_vk_image *r = im->base ? im->base : im;
    if (r->pending && g_readback_vk) bsync(g_readback_vk);
    // The readback uses the one command pool and queue: under the batch lock, because this is also reached from threads other than the one that commits (replaceRegion, getBytes).
    if (r->gpudirty && !r->hostmem && g_readback_vk) { batch_lock(); if (r->gpudirty) image_readback_now(g_readback_vk, r); batch_unlock(); }
    if (r->hostmem) return r->hostptr;
    stage_zero(r);
    return r->stage ? rn_vk_buffer_contents(r->stage) : NULL;
}
void *rn_vk_image_staging_overwrite(rn_vk_image *im, int *was_unzeroed) {
    if (was_unzeroed) *was_unzeroed = 0;
    if (!im) return NULL;
    rn_vk_image *r = im->base ? im->base : im;
    if (im != r || r->levels > 1 || r->d > 1 || r->array) return rn_vk_image_staging(im);
    if (r->pending && g_readback_vk) bsync(g_readback_vk);
    if (r->hostmem) return r->hostptr;
    if (r->gpudirty) { batch_lock(); r->gpudirty = 0; batch_unlock(); }
    rn_vk_buffer *st = stage_ensure_opt(NULL, r, 0);
    if (!st) return NULL;
    if (__atomic_load_n(&r->unzeroed, __ATOMIC_ACQUIRE)) {
        pthread_mutex_lock(&g_zero_mu);
        if (r->unzeroed) { __atomic_store_n(&r->unzeroed, 0, __ATOMIC_RELEASE); if (was_unzeroed) *was_unzeroed = 1; }
        pthread_mutex_unlock(&g_zero_mu);
    }
    return rn_vk_buffer_contents(st);
}
void rn_vk_image_host_wrote(rn_vk_image *im) { (im->base ? im->base : im)->dirty = 1; }
static void image_really_destroy(rn_vk *vk, rn_vk_image *im);
static void image_release(rn_vk *vk, rn_vk_image *im, int unused) {
    if (!im) return;
    bindless_release(vk, 0, im->bslot); im->bslot = 0;
    if (!unused) {   // fast-path: textures retained by live command buffers have pending==0 at dealloc; avoid blocking on g_bmu during rn_wait_fences
        rn_vk_image *r = im->base ? im->base : im;
        if (__atomic_load_n(&r->pending, __ATOMIC_ACQUIRE)) {
            batch_lock();
            if (__atomic_load_n(&r->pending, __ATOMIC_RELAXED)) batch_flush(vk);
            batch_unlock();
        }
    }
    if (im->base) {                                                  // a view: only its own image view
        if (im->view0 && im->view0 != im->view) vk->DestroyImageView(vk->dev, im->view0, NULL);
        if (im->view) vk->DestroyImageView(vk->dev, im->view, NULL);
        free(im);
        return;
    }
    if (im->storeProxy) { rn_vk_image_destroy(vk, im->storeProxy); im->storeProxy = NULL; }
    if (!im->hostmem && !im->swizzled && !RN_IMG_MS(im) && im->img && im->view && im->texel && !rn_switch(&g_sw_nopool, "/Users/Shared/rednavi-nopool")) {          // kept for reuse
        const unsigned long long bytes = im->hbytes;
        rn_vk_image *evict[RN_IMG_POOL_MAX]; unsigned ne = 0; int kept = 0;
        pthread_mutex_lock(&g_img_pool_lock);
        if (bytes <= RN_IMG_POOL_BYTES / 4) {
            while (g_img_pool_n && (g_img_pool_n >= RN_IMG_POOL_MAX || g_img_pool_bytes + bytes > RN_IMG_POOL_BYTES)) {      // the oldest go
                rn_vk_image *o = g_img_pool[0];
                g_img_pool_bytes -= o->hbytes;
                memmove(g_img_pool, g_img_pool + 1, (--g_img_pool_n) * sizeof(*g_img_pool));
                evict[ne++] = o;
            }
            g_img_pool[g_img_pool_n++] = im; g_img_pool_bytes += bytes; kept = 1;
        }
        pthread_mutex_unlock(&g_img_pool_lock);
        for (unsigned i = 0; i < ne; i++) image_really_destroy(vk, evict[i]);
        if (kept) { __atomic_fetch_add(&rn_vk_imgstat[2], 1, __ATOMIC_RELAXED); return; }
    }
    image_really_destroy(vk, im);
}
void rn_vk_image_destroy(rn_vk *vk, rn_vk_image *im) { image_release(vk, im, 0); }
void rn_vk_image_discard(rn_vk *vk, rn_vk_image *im) { image_release(vk, im, 1); }
// Freeing the memory of an image unmaps its GPU address range through the kernel (about 1 ms each; a Genie minimize frees dozens per frame, 7% of WindowServer's main thread in a sample):
// the caller is the thread that composes the next frame, so the free runs on a queue of its own. Nothing touches the image after the call.
static void image_destroy_now(rn_vk *vk, rn_vk_image *im);
typedef struct { rn_vk *vk; rn_vk_image *im; } image_destroy_job;
static void image_destroy_job_run(void *ctx) { image_destroy_job *j = ctx; image_destroy_now(j->vk, j->im); free(j); }
static void image_really_destroy(rn_vk *vk, rn_vk_image *im) {
    static dispatch_queue_t q; static dispatch_once_t once;
    dispatch_once(&once, ^{ q = dispatch_queue_create("rednavi.imagefree", DISPATCH_QUEUE_SERIAL); });
    image_destroy_job *j = malloc(sizeof(*j));
    if (!j) { image_destroy_now(vk, im); return; }
    j->vk = vk; j->im = im;
    dispatch_async_f(q, j, image_destroy_job_run);
}
static void image_destroy_now(rn_vk *vk, rn_vk_image *im) {
    if (im->view0 && im->view0 != im->view) vk->DestroyImageView(vk->dev, im->view0, NULL);
    if (im->view) vk->DestroyImageView(vk->dev, im->view, NULL);
    if (im->over) { vk->DestroyBuffer(vk->dev, im->over->buf, NULL); free(im->over); }      // it owns no memory
    if (im->img) vk->DestroyImage(vk->dev, im->img, NULL);
    if (im->mem && !(im->memsize && image_mem_keep(vk, im->mem, im->memsize, im->memtype))) vk->FreeMemory(vk->dev, im->mem, NULL);
    rn_vk_buffer_destroy(vk, im->stage);
    free(im->rec); free(im->sub); free(im->aft);
    free(im);
}

typedef struct { uint32_t local[3], groups[3], pc[12]; } region;

// Metal lets a kernel write a texture whose format Vulkan cannot bind as a storage image: the sRGB formats (the wallpaper blur and the icon passes of the iOS simulator write
// BGRA8Unorm_sRGB) and BGR10A2. Such a texture gets a linear RGBA16F stand-in of its size. The kernel reads and writes the stand-in; the texture is blitted into it before the
// dispatch and out of it afterwards, and the blit converts the format both ways (the sRGB encoding included, which is what Metal does for a write to an sRGB texture). Only a
// first level of a plain 2D image (the level a kernel can write through its view); the same idea as the stand-ins of the iOS simulator work of darrenintr/RedNavi_navi33, written for this image layout.
typedef struct { rn_vk_image *real[RN_VK_MAX_BINDINGS], *proxy[RN_VK_MAX_BINDINGS]; unsigned n; } store_proxies;
static atomic_ullong g_store_proxies_made;
static int store_proxy_allowed(const rn_vk_image *im) {
    if (!im || im->storage || im->hostmem || RN_IMG_MS(im) || im->array || im->d != 1) return 0;   // a storage binding writes level 0 of its view (view0), so one level of the stand-in is enough
    switch (im->fmt) {
    case VK_FORMAT_R8G8B8A8_SRGB: case VK_FORMAT_B8G8R8A8_SRGB: case VK_FORMAT_A2R10G10B10_UNORM_PACK32: case VK_FORMAT_A2B10G10R10_UNORM_PACK32: case VK_FORMAT_B8G8R8A8_UNORM: return 1;
    default: return 0;
    }
}
// Made before the submit lock is taken (an image is not created under it); the dispatch only uses what is there.
static void store_proxy_prepare(rn_vk *vk, rn_vk_image *im) {
    if (!store_proxy_allowed(im)) return;
    rn_vk_image *root = im->base ? im->base : im;
    if (im->storeProxy) return;
    VkFormatProperties own, half;
    vk->GetPhysicalDeviceFormatProperties(vk->pd, root->fmt, &own);
    vk->GetPhysicalDeviceFormatProperties(vk->pd, VK_FORMAT_R16G16B16A16_SFLOAT, &half);
    const VkFormatFeatureFlags blit = VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_BLIT_DST_BIT;
    if ((own.optimalTilingFeatures & blit) != blit || (half.optimalTilingFeatures & (blit | VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT)) != (blit | VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT)) return;
    rn_vk_image *proxy = rn_vk_image_create(vk, RN_VK_RGBA16F, im->w, im->h);
    if (!proxy) return;
    if (!proxy->storage) { rn_vk_image_destroy(vk, proxy); return; }
    im->storeProxy = proxy;
    if (rn_log && atomic_fetch_add(&g_store_proxies_made, 1) < 8) rn_log("rn_vk: %ux%u texture of Vulkan format %u gets a linear RGBA16F stand-in for kernel writes", im->w, im->h, (unsigned)im->fmt);
}
static rn_vk_image *store_target(store_proxies *sp, rn_vk_image *im) {
    if (!sp || !im->storeProxy) return NULL;
    for (unsigned i = 0; i < sp->n; i++) if (sp->real[i] == im) return im->storeProxy;
    if (sp->n == RN_VK_MAX_BINDINGS) return NULL;
    sp->real[sp->n] = im; sp->proxy[sp->n++] = im->storeProxy;
    return im->storeProxy;
}
// The blits of one dispatch: the textures into their stand-ins (to_proxy) before the kernel runs, out of them after it. Both images are in GENERAL (images_in).
static void store_proxies_blit(rn_vk *vk, VkCommandBuffer cb, const store_proxies *sp, int to_proxy) {
    if (!sp || !sp->n) return;
    VkMemoryBarrier before = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
                              .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT};
    vk->CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &before, 0, NULL, 0, NULL);
    for (unsigned i = 0; i < sp->n; i++) {
        rn_vk_image *real = sp->real[i], *proxy = sp->proxy[i], *root = real->base ? real->base : real;
        const VkImageSubresourceLayers realLayers = {VK_IMAGE_ASPECT_COLOR_BIT, real->base ? real->blevel : 0, 0, 1};
        const VkImageSubresourceLayers proxyLayers = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        const int32_t w = (int32_t)real->w, h = (int32_t)real->h;
        const VkImageBlit blit = {.srcSubresource = to_proxy ? realLayers : proxyLayers, .srcOffsets = {{0, 0, 0}, {w, h, 1}},
                                  .dstSubresource = to_proxy ? proxyLayers : realLayers, .dstOffsets = {{0, 0, 0}, {w, h, 1}}};
        vk->CmdBlitImage(cb, to_proxy ? root->img : proxy->img, VK_IMAGE_LAYOUT_GENERAL, to_proxy ? proxy->img : root->img, VK_IMAGE_LAYOUT_GENERAL, 1, &blit, VK_FILTER_NEAREST);
    }
    VkMemoryBarrier after = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
                             .dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT};
    vk->CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &after, 0, NULL, 0, NULL);
}
static void store_proxies_prepare(rn_vk *vk, const rn_vk_compute *c, const rn_vk_arg *args) {
    for (unsigned i = 0; i < c->nbind; i++) if (c->kinds[i] == RN_VK_STORAGE_IMAGE && args[i].image) store_proxy_prepare(vk, args[i].image);
}

// Fills the descriptor writes of one set from the resources of a dispatch or a draw. Every image goes into `in` (it must be current on the card before the work), the ones the shader
// may write into `out` (copied back afterwards). 0, or 4 (buffer offset) or 6 (resource missing or unusable).
typedef struct {
    rn_vk_image *target;
    rn_vk_image *snapshot;
} rn_color_feedback;

static int same_backing_image(const rn_vk_image *a, const rn_vk_image *b) {
    if (!a || !b) return 0;
    const rn_vk_image *ra = a->base ? a->base : a;
    const rn_vk_image *rb = b->base ? b->base : b;
    if (ra == rb) return 1;
    // Two live zero-copy MTLTexture wrappers over the same IOSurface hold distinct
    // rn_vk_image objects pointing at the same hostptr.
    return ra->hostmem && rb->hostmem && ra->hostptr && ra->hostptr == rb->hostptr &&
           ra->w == rb->w && ra->h == rb->h && ra->hostpitch == rb->hostpitch;
}

static int snapshot_view_matches(const rn_vk_image *im, const rn_vk_image *target) {
    if (!im || !target) return 0;
    return same_backing_image(im, target) && im->fmt == target->fmt &&
           im->blevel == target->blevel &&
           (im->levels ? im->levels : 1) == (target->levels ? target->levels : 1) &&
           !im->swizzled && !im->array && im->d == 1;
}

static int fill_writes(rn_vk *vk, unsigned n, const unsigned *kinds, const unsigned *binds, const VkSampler *statics, const rn_vk_arg *args, VkDescriptorSet set, VkDescriptorSet inset, VkDescriptorBufferInfo *bi,
                       VkDescriptorImageInfo *ii, VkWriteDescriptorSet *w, rn_vk_image **in, unsigned *nin, rn_vk_image **out, unsigned *nout, store_proxies *sp, const rn_color_feedback *cf) {
    for (unsigned i = 0; i < n; i++) {
        w[i] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = binds[i] & 0xFFFF, .dstArrayElement = binds[i] >> 16, .descriptorCount = 1, .descriptorType = desc_type(kinds[i])};
        const rn_vk_arg *a = &args[i];
        switch (kinds[i]) {
        case RN_VK_BUFFER:
            if (!a->buffer) return 6;
            if (a->offset % vk->storageAlign || a->offset >= a->buffer->size) {
                static int said; if (rn_log && said++ < 20) rn_log("rn_vk: buffer at binding %u: offset %llu, buffer size %llu, storage alignment %llu", binds[i], (unsigned long long)a->offset, (unsigned long long)a->buffer->size, (unsigned long long)vk->storageAlign);
                return 4;
            }
            bi[i] = (VkDescriptorBufferInfo){.buffer = a->buffer->buf, .offset = a->offset, .range = a->buffer->size - a->offset};
            w[i].pBufferInfo = &bi[i];
            break;
        case RN_VK_SAMPLED_IMAGE:
        case RN_VK_STORAGE_IMAGE:
            if (!a->image) return 6;
            {
                rn_vk_image *bound = a->image;
                if (kinds[i] == RN_VK_STORAGE_IMAGE && !a->image->storage) {
                    bound = store_target(sp, a->image);
                    if (!bound) {
                        static int said; if (rn_log && said++ < 20) rn_log("rn_vk: the image at the binding %u cannot be a storage image: Vulkan format %u, %ux%ux%u, %u levels, %u samples, view %d, host memory %d", binds[i], (unsigned)a->image->fmt, a->image->w, a->image->h, a->image->d, a->image->levels, a->image->samples, a->image->base != NULL, a->image->hostmem);
                        return 6;
                    }
                }
                VkImageView view = kinds[i] == RN_VK_STORAGE_IMAGE ? bound->view0 : bound->view;
                if (kinds[i] == RN_VK_SAMPLED_IMAGE && cf && cf->target && cf->snapshot && snapshot_view_matches(a->image, cf->target)) {
                    view = cf->snapshot->view;
                }
                ii[i] = (VkDescriptorImageInfo){.imageView = view, .imageLayout = VK_IMAGE_LAYOUT_GENERAL};
            }
            w[i].pImageInfo = &ii[i];
            in[(*nin)++] = a->image;
            if (kinds[i] == RN_VK_STORAGE_IMAGE) out[(*nout)++] = a->image;
            break;
        case RN_VK_INPUT_ATTACHMENT:                              // framebuffer fetch: the render target itself (already part of the pass), in the input attachment set
            if (!a->image || !inset) return 6;
            w[i].dstSet = inset;
            ii[i] = (VkDescriptorImageInfo){.imageView = a->image->view0, .imageLayout = VK_IMAGE_LAYOUT_GENERAL};
            w[i].pImageInfo = &ii[i];
            break;
        case RN_VK_SAMPLER:
            if (!a->sampler) return 6;
            ii[i] = (VkDescriptorImageInfo){.sampler = a->sampler->s};
            w[i].pImageInfo = &ii[i];
            break;
        default:
            ii[i] = (VkDescriptorImageInfo){.sampler = statics[i]};
            w[i].pImageInfo = &ii[i];
            break;
        }
    }
    return 0;
}


// Batching. A command buffer's render passes are recorded into one Vulkan command buffer and submitted once, at rn_vk_batch_end or when something else needs the card's results (a dispatch, a copy, the
// host reading an image the batch uses, an image being destroyed): one submit and one wait per command buffer instead of per pass. The mutex is held from begin to end, so other threads that touch
// an image in flight wait for the end of the batch instead of racing it.
static pthread_mutex_t g_bmu; static pthread_once_t g_bmu_once = PTHREAD_ONCE_INIT;
static void bmu_init(void) { pthread_mutexattr_t a; pthread_mutexattr_init(&a); pthread_mutexattr_settype(&a, PTHREAD_MUTEX_RECURSIVE); pthread_mutex_init(&g_bmu, &a); }
static void batch_lock(void) { pthread_once(&g_bmu_once, bmu_init); pthread_mutex_lock(&g_bmu); }
static void batch_unlock(void) { pthread_mutex_unlock(&g_bmu); }
void rn_vk_batch_lock(void) { batch_lock(); }
void rn_vk_batch_unlock(void) { batch_unlock(); }
uint64_t rn_vk_fence_ticks;
uint64_t rn_vk_cbstat[2];                       // dispatches recorded into a batch, batch submits (logged with the commit times)
static void batch_hold(rn_vk *vk, rn_vk_image *im) {
    rn_vk_image *r = im->base ? im->base : im;
    if (r->pending) return;
    if (vk->nbimg == vk->capbimg) { vk->capbimg = vk->capbimg ? vk->capbimg * 2 : 64; vk->bimg = realloc(vk->bimg, vk->capbimg * sizeof(*vk->bimg)); }
    vk->bimg[vk->nbimg++] = r; __atomic_store_n(&r->pending, 1, __ATOMIC_RELEASE);
}
// Profile of the batched dispatches (/Users/Shared/rednavi-prof): per kernel, the time on the card between two timestamps around each dispatch, and the bytes of the buffers bound
// to it by where they live (host memory, CPU-visible VRAM, device VRAM). Filled under the batch lock; rn_vk_prof_dump writes the lines and starts over.
__thread const char *rn_vk_prof_name;
static struct { char name[120]; uint64_t n, ns, mem[3]; } g_prof[1500]; static unsigned g_nprof;
static int g_sw_prof = -1;
static unsigned prof_slot(const char *name) {
    unsigned i = 0; while (i < g_nprof && strncmp(g_prof[i].name, name, sizeof(g_prof[i].name) - 1)) i++;
    if (i == g_nprof) { if (g_nprof == 1500) return 1499; snprintf(g_prof[i].name, sizeof(g_prof[i].name), "%s", name); g_nprof++; }
    return i;
}
static void prof_collect(rn_vk *vk, int ok) {
    uint64_t ts[512];
    if (ok && vk->nq && vk->GetQueryPoolResults(vk->dev, vk->qp, 0, 2 * vk->nq, sizeof(uint64_t) * 2 * vk->nq, ts, sizeof(uint64_t), VK_QUERY_RESULT_64_BIT) == VK_SUCCESS)
        for (unsigned i = 0; i < vk->nq; i++) {
            const unsigned k = vk->qrec[i].kernel;
            g_prof[k].n++; g_prof[k].ns += (uint64_t)((double)(ts[2 * i + 1] - ts[2 * i]) * vk->tsPeriod);
            {   // RN_PROF_EACH: every dispatch's card time, and the gap since the previous one ended, to stderr
                static int each = -1; if (each < 0) each = getenv("RN_PROF_EACH") != NULL;
                if (each) fprintf(stderr, "rnprof %s %.3f gap %.3f\n", g_prof[k].name, (ts[2 * i + 1] - ts[2 * i]) * vk->tsPeriod / 1e6, i ? (ts[2 * i] - ts[2 * i - 1]) * vk->tsPeriod / 1e6 : 0.0);
            }
            for (int m = 0; m < 3; m++) g_prof[k].mem[m] += vk->qrec[i].mem[m];
        }
    vk->nq = 0;
}
void rn_vk_prof_dump(void (*line)(const char *)) {
    if (!g_nprof) return;
    batch_lock();
    for (unsigned i = 0; i < g_nprof; i++) {
        if (!g_prof[i].n) continue;
        char t[256];
        snprintf(t, sizeof(t), "prof %s: %llu dispatches, %.2f ms on the card, MB bound per dispatch host %.1f, visible VRAM %.1f, VRAM %.1f", g_prof[i].name, g_prof[i].n, g_prof[i].ns / 1e6,
                 g_prof[i].mem[0] / 1e6 / g_prof[i].n, g_prof[i].mem[1] / 1e6 / g_prof[i].n, g_prof[i].mem[2] / 1e6 / g_prof[i].n);
        line(t);
        g_prof[i].n = g_prof[i].ns = 0; memset(g_prof[i].mem, 0, sizeof(g_prof[i].mem));
    }
    batch_unlock();
}
int rn_vk_snap_on, rn_vk_snap_small; unsigned rn_vk_snap_seq; void (*rn_vk_snap_hook)(unsigned, unsigned, uint32_t, uint32_t, const uint8_t *);
#include <execinfo.h>
// The constants of a batch are collected in RAM and go to the arena's VRAM in one copy per arena, right before the submit that reads them (batch lock held). Written one by one, each binding was
// a partly filled write-combined line over PCIe: a quarter of the commit thread's time with 5000 draws per frame (WebGL in Brave, 2026-12-23).
static void arena_send(rn_vk *vk) {
    for (unsigned i = 0; i < vk->narena; i++) {
        if (!vk->arena[i].ram || vk->arena[i].used <= vk->arena[i].sent) continue;
        memcpy((uint8_t *)rn_vk_buffer_contents(vk->arena[i].b) + vk->arena[i].sent, vk->arena[i].ram + vk->arena[i].sent, vk->arena[i].used - vk->arena[i].sent);
        vk->arena[i].sent = vk->arena[i].used;
    }
}
static int batch_flush(rn_vk *vk) {
    if (!vk->brec) return 0;
    {   // RN_FLUSH_BT: the callers of each submit, as offsets in this image (atos -o RedNaviMTLDriver -l 0 <offsets>)
        static int bt = -1; if (bt < 0) bt = getenv("RN_FLUSH_BT") != NULL;
        if (bt) { void *f[6]; const int n = backtrace(f, 6); Dl_info di; char line[200]; int o = snprintf(line, sizeof line, "rnflush");
            for (int i = 1; i < n && o < (int)sizeof line - 20; i++) o += snprintf(line + o, sizeof line - o, " 0x%lx", dladdr(f[i], &di) && di.dli_fbase ? (unsigned long)((char *)f[i] - (char *)di.dli_fbase) : 0ul);
            fprintf(stderr, "%s\n", line); }
    }
    vk->brec = 0;
    int rc = 3;
    VkCommandBuffer cb = vk->rcb;
    {   // everything the batch wrote is visible to the host once its fence has signalled
        VkMemoryBarrier hv = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT, .dstAccessMask = VK_ACCESS_HOST_READ_BIT};
        vk->CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &hv, 0, NULL, 0, NULL);
    }
    __atomic_fetch_add(&rn_vk_cbstat[1], 1, __ATOMIC_RELAXED);
    if (vk->spq) vk->CmdWriteTimestamp(cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, vk->spq, 1);
    if (vk->EndCommandBuffer(cb) == VK_SUCCESS) {
        if (!vk->rfence) {
            VkFenceCreateInfo fci = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
            if (vk->CreateFence(vk->dev, &fci, NULL, &vk->rfence) != VK_SUCCESS) vk->rfence = VK_NULL_HANDLE;
        }
        if (vk->rfence) {
            vk->ResetFences(vk->dev, 1, &vk->rfence);
            VkSubmitInfo si = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cb};
            for (unsigned i = 0; i < vk->nbimg; i++) if (vk->bimg[i]->recn && vk->bimg[i]->stage) memcpy(vk->bimg[i]->sub, rn_vk_buffer_contents(vk->bimg[i]->stage), vk->bimg[i]->recn);
            arena_send(vk);
            if (rn_qsubmit(vk, vk->queue, 1, &si, vk->rfence) == VK_SUCCESS) {
                const uint64_t wt0 = mach_absolute_time();
                // Outside WindowServer the fence is polled for up to 20 ms first: the kext's wait checks every 20 us for 2 ms and then sleeps 1 ms at a time, so a longer
                // command buffer was reported up to 1 ms late (Geekbench times commit to completion). RN_FENCE_SPIN_US sets the limit (0: off).
                static int spinUs = -1;
                if (spinUs < 0) { const char *e = getenv("RN_FENCE_SPIN_US"); spinUs = e ? atoi(e) : 0; }   // 500 us outside WindowServer (RN_FENCE_CHECK found no early fence, 2026-12-14; an early version reported fences done too soon)
                VkResult wr = VK_TIMEOUT;
                if (spinUs > 0) {
                    mach_timebase_info_data_t tb; mach_timebase_info(&tb);
                    const uint64_t lim = wt0 + (uint64_t)spinUs * 1000u * tb.denom / tb.numer;
                    while ((wr = vk->WaitForFences(vk->dev, 1, &vk->rfence, VK_TRUE, 0)) != VK_SUCCESS && mach_absolute_time() < lim) {}   // not only VK_TIMEOUT: before the work is attached the poll fails
                }
                if (wr == VK_SUCCESS && spinUs > 0 && vk->spq && getenv("RN_FENCE_CHECK")) {   // diagnostic: a fence the poll saw done while the card's last timestamp is not written yet
                    uint64_t ts[2]; static unsigned early, seen;
                    seen++;
                    if (vk->GetQueryPoolResults(vk->dev, vk->spq, 0, 2, sizeof(ts), ts, sizeof(uint64_t), VK_QUERY_RESULT_64_BIT) == VK_NOT_READY && early++ < 50)
                        fprintf(stderr, "rnfence early %u of %u\n", early, seen);
                }
                if (wr != VK_SUCCESS) wr = vk->WaitForFences(vk->dev, 1, &vk->rfence, VK_TRUE, 30000000000ull);
                rc = wr == VK_SUCCESS ? 0 : 3;
                __atomic_fetch_add(&rn_vk_fence_ticks, mach_absolute_time() - wt0, __ATOMIC_RELAXED);
                if (rc == 3) { vk->DestroyFence(vk->dev, vk->rfence, NULL); vk->rfence = VK_NULL_HANDLE; }
            }
        }
    }
    prof_collect(vk, !rc);
    if (!rc && vk->spq) {   // the card's time for this submit, placed so that it ends when the fence was seen
        uint64_t ts[2];
        if (vk->GetQueryPoolResults(vk->dev, vk->spq, 0, 2, sizeof(ts), ts, sizeof(uint64_t), VK_QUERY_RESULT_64_BIT) == VK_SUCCESS && ts[1] >= ts[0]) {
            static mach_timebase_info_data_t tb; if (!tb.denom) mach_timebase_info(&tb);
            const double end = (double)mach_absolute_time() * tb.numer / tb.denom / 1e9, dur = (double)(ts[1] - ts[0]) * vk->tsPeriod / 1e9;
            if (!vk->spOn) { vk->spStart = end - dur; vk->spOn = 1; vk->spN = 0; vk->spBusy = 0; }
            vk->spEnd = end; vk->spN++; vk->spBusy += dur;
        }
    }
    for (unsigned i = 0; i < vk->naft; i++) {
        if (!rc && vk->aft[i].im->recn) { memcpy(vk->aft[i].im->aft, rn_vk_buffer_contents(vk->aft[i].b), vk->aft[i].im->recn); vk->aft[i].im->aftok = 1; }
        rn_vk_buffer_destroy(vk, vk->aft[i].b);
    }
    vk->naft = 0;
    for (unsigned i = 0; i < vk->nsnap; i++) {
        if (!rc && rn_vk_snap_hook) rn_vk_snap_hook(vk->snap[i].seq, vk->snap[i].draw, vk->snap[i].w, vk->snap[i].h, (const uint8_t *)rn_vk_buffer_contents(vk->snap[i].b));
        rn_vk_buffer_destroy(vk, vk->snap[i].b);
    }
    vk->nsnap = 0;
    while (vk->nretired) buffer_destroy_now(vk, vk->retiredBuf[--vk->nretired]);   // released during the recording, the card is done with the batch
    for (unsigned i = 0; i < vk->nbfb; i++) vk->DestroyFramebuffer(vk->dev, vk->bfb[i], NULL);
    vk->nbfb = 0;
    for (unsigned i = 0; i < vk->nbimg; i++) __atomic_store_n(&vk->bimg[i]->pending, 0, __ATOMIC_RELEASE);
    vk->nbimg = 0; vk->bounceOff = 0;
    // The sets of the batch go with it. The pool is reset here and not at the next first dispatch or pass: a copy can be the first thing recorded after a flush.
    if (vk->rpool) {
        if (!rc) vk->ResetDescriptorPool(vk->dev, vk->rpool, 0);
        else { vk->DestroyDescriptorPool(vk->dev, vk->rpool, NULL); vk->rpool = VK_NULL_HANDLE; vk->rpoolSets = 0; }   // the card may still read them
    }
    vk->rpoolUsedSets = 0; memset(vk->rpoolUsed, 0, sizeof(vk->rpoolUsed));
    vk->bdisp = 0;
    if (rc) vk->brc = rc;
    return rc;
}
// Whatever needs the card's results or the card idle calls this first.
static void bsync(rn_vk *vk) {
    if (!vk) return;
    pthread_once(&g_bmu_once, bmu_init);
    pthread_mutex_lock(&g_bmu);
    batch_flush(vk);
    pthread_mutex_unlock(&g_bmu);
}
void rn_vk_batch_sync(rn_vk *vk) { bsync(vk); }
// Experiment (/Users/Shared/rednavi-hostlock): host writes to an image's host copy are made under the batch mutex, which the thread that records a batch holds until the submit has run. Without it a
// write can overlap a copy to the card that reads the same host copy (the check of `pending` in rn_vk_image_staging is made without the lock).
static int g_sw_hostlock = -1;
void rn_vk_host_lock(void) { if (rn_switch(&g_sw_hostlock, "/Users/Shared/rednavi-hostlock")) batch_lock(); }
void rn_vk_host_unlock(void) { if (rn_switch(&g_sw_hostlock, "/Users/Shared/rednavi-hostlock")) batch_unlock(); }
// The GPU span of the submits since the last call (seconds on the mach_absolute_time clock, as CACurrentMediaTime): 0 when there was none. Call it with the batch lock held.
int rn_vk_span_n; double rn_vk_span_busy;
int rn_vk_gpu_span(rn_vk *vk, double *start, double *end) { if (!vk || !vk->spOn) { rn_vk_span_n = 0; rn_vk_span_busy = 0; return 0; } *start = vk->spStart; *end = vk->spEnd; vk->spOn = 0; rn_vk_span_n = vk->spN; rn_vk_span_busy = vk->spBusy; return 1; }
// the last span's submit count and summed card time (diagnostics)
void rn_vk_batch_begin(rn_vk *vk) { pthread_once(&g_bmu_once, bmu_init); pthread_mutex_lock(&g_bmu); vk->brc = 0; vk->bopen++; }
int rn_vk_batch_end(rn_vk *vk) { batch_flush(vk); const int rc = vk->brc; vk->brc = 0; if (vk->bopen > 0) vk->bopen--; pthread_mutex_unlock(&g_bmu); return rc; }
// Waiting for something other than the card (an event another thread signals): the batch ends, and the lock is let go until the wait is over.
static void image_pending_wait(rn_vk *vk, rn_vk_image *r) { if (r->pending) bsync(vk); }

// The images of a submission: the first use takes an image out of UNDEFINED (its layout stays GENERAL, which sampling, storage and attachment use all accept) and what the host wrote goes in.
#define RN_BATCH_DISPATCHES 2048
void (*rn_vk_cbatch_hook)(const char *prog, int on);   // set by the plug-in: says in its log, once per process, whether dispatches are batched
static int cbatch_on(void) {
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("RN_CBATCH");
        on = e ? e[0] == '1' : strcmp(getprogname(), "WindowServer") != 0 && access("/Users/Shared/rednavi-nocbatch", F_OK) != 0;
        if (rn_vk_cbatch_hook) rn_vk_cbatch_hook(getprogname(), on);
    }
    return on;
}
static int g_sw_nohostbarrier = -1, g_sw_noupbarrier = -1;
// The image lists of a pass have an entry per texture and draw, so the same few images come thousands of times (WebGL Aquarium with 10000 fish: about 30000 entries). Each walk over a
// list takes a number of its own and leaves it on the images it has seen; comparing every entry with all earlier ones took over 100 ms per frame there. A walk on another thread can only
// make an image look new again, and handling it twice does no harm.
static uint32_t g_image_list;
static uint32_t image_list_begin(void) { uint32_t v; while (!(v = __atomic_add_fetch(&g_image_list, 1, __ATOMIC_RELAXED))) {} return v; }     // never 0, the value of a new image
static int image_first_in_list(rn_vk_image *r, uint32_t list) { if (__atomic_load_n(&r->listed, __ATOMIC_RELAXED) == list) return 0; __atomic_store_n(&r->listed, list, __ATOMIC_RELAXED); return 1; }
static void images_in(rn_vk *vk, VkCommandBuffer cb, rn_vk_image *const *im, unsigned n) {
    const uint32_t list = image_list_begin();
    // The host copies are written by the CPU and read by the card's transfer: the card's caches can hold older lines of the same host buffers (the same small copy is rewritten every frame),
    // so the host writes are made visible to the transfer stage first. (Experiment: /Users/Shared/rednavi-nohostbarrier turns it off.)
    if (n && !rn_switch(&g_sw_nohostbarrier, "/Users/Shared/rednavi-nohostbarrier")) {
        VkMemoryBarrier hb = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_HOST_WRITE_BIT | VK_ACCESS_MEMORY_WRITE_BIT, .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_MEMORY_READ_BIT};
        vk->CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_HOST_BIT | VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &hb, 0, NULL, 0, NULL);
    }
    int copied = 0;
    for (unsigned i = 0; i < n; i++) {
        rn_vk_image *r = im[i]->base ? im[i]->base : im[i];
        if (!image_first_in_list(r, list)) continue;
        if (!r->initialized) {
            VkImageMemoryBarrier ib = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, .srcAccessMask = 0, .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .oldLayout = r->hostmem ? VK_IMAGE_LAYOUT_PREINITIALIZED : VK_IMAGE_LAYOUT_UNDEFINED,
                                       .newLayout = VK_IMAGE_LAYOUT_GENERAL, .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .image = r->img,
                                       .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS}};
            vk->CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &ib);
            r->initialized = 1;
        }
        if (r->dirty && RN_IMG_MS(r)) {             // a multisample image has no upload: its first use clears it (its host copy is zero and stays so)
            const VkClearColorValue zero = {{0, 0, 0, 0}};
            const VkImageSubresourceRange rg = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            vk->CmdClearColorImage(cb, r->img, VK_IMAGE_LAYOUT_GENERAL, &zero, 1, &rg);
            r->dirty = 0;
            copied = 1;
        } else if (r->dirty && !r->hostmem && !getenv("RN_NO_CARDCLEAR") && __atomic_load_n(&r->unzeroed, __ATOMIC_ACQUIRE) && !(r->fmt >= VK_FORMAT_BC1_RGB_UNORM_BLOCK && r->fmt <= VK_FORMAT_ASTC_12x12_SRGB_BLOCK)
                   && !(r->fmt >= VK_FORMAT_D16_UNORM && r->fmt <= VK_FORMAT_D32_SFLOAT_S8_UINT)) {
            // The host copy still stands for zeros nobody wrote (a new or reused image): clear on the card instead of copying the zeros over PCIe (105 MB took 8.5 ms in Geekbench RAW).
            const VkClearColorValue zero = {{0, 0, 0, 0}};
            const VkImageSubresourceRange rg = {VK_IMAGE_ASPECT_COLOR_BIT, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS};
            vk->CmdClearColorImage(cb, r->img, VK_IMAGE_LAYOUT_GENERAL, &zero, 1, &rg);
            r->dirty = 0;
            copied = 1;
        } else if (r->dirty && !r->hostmem) {
            VkBufferImageCopy bc = level_copy(r, 0), bcl[16];
            const uint32_t nl = r->levels > 16 ? 16 : r->levels ? r->levels : 1;
            for (uint32_t l = 0; l < nl; l++) bcl[l] = level_copy(r, l);
            stage_zero(r);
            if (!r->stage) continue;
            vk->CmdCopyBufferToImage(cb, r->stage->buf, r->img, VK_IMAGE_LAYOUT_GENERAL, nl, bcl);
            r->dirty = 0;
            copied = 1;
            if (rn_vk_snap_hook) {   // a capture is running: the host copy as it is when the upload is recorded (rec) and, at the submit, as it is then (sub)
                const size_t nb = (size_t)r->w * r->h * r->d * r->texel;
                if (nb <= 65536) {
                    if (r->recn != nb) { free(r->rec); free(r->sub); free(r->aft); r->rec = malloc(nb); r->sub = malloc(nb); r->aft = malloc(nb); r->recn = r->rec && r->sub && r->aft ? nb : 0; }
                    r->aftok = 0;
                    if (r->recn) {
                        memcpy(r->rec, rn_vk_buffer_contents(r->stage), nb); memcpy(r->sub, r->rec, nb);
                        if (vk->naft < 64) {   // the card's copy right after the upload, to be compared with what is there after the passes
                            rn_vk_buffer *ab = rn_vk_buffer_create(vk, nb);
                            if (ab) {
                                VkMemoryBarrier tb = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT};
                                vk->CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &tb, 0, NULL, 0, NULL);
                                vk->CmdCopyImageToBuffer(cb, r->img, VK_IMAGE_LAYOUT_GENERAL, ab->buf, 1, &bc);
                                VkMemoryBarrier hb2 = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .dstAccessMask = VK_ACCESS_HOST_READ_BIT | VK_ACCESS_SHADER_READ_BIT};
                                vk->CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT | VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &hb2, 0, NULL, 0, NULL);
                                vk->aft[vk->naft].im = r; vk->aft[vk->naft].b = ab; vk->naft++;
                            }
                        }
                    }
                }
            }
        }
    }
    if (copied && !rn_switch(&g_sw_noupbarrier, "/Users/Shared/rednavi-noupbarrier")) {   // the uploads are made visible to every later stage, whether or not a capture runs (Experiment: rednavi-noupbarrier turns it off)
        VkMemoryBarrier ub = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT};
        vk->CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &ub, 0, NULL, 0, NULL);
    }
}
// After the work: the images the shaders wrote are copied to their host copies. The caller has made the writes visible to the transfer stage.
static void images_out(rn_vk *vk, VkCommandBuffer cb, rn_vk_image *const *im, unsigned n) {
    unsigned done = 0;
    const uint32_t list = image_list_begin();
    for (unsigned i = 0; i < n; i++) {
        rn_vk_image *r = im[i]->base ? im[i]->base : im[i];
        if (!image_first_in_list(r, list) || r->hostmem || RN_IMG_MS(r)) continue;            // an image over host memory is already where the host reads it; a multisample image is never read back
        VkBufferImageCopy bcl[16];
        const uint32_t nl = r->levels > 16 ? 16 : r->levels ? r->levels : 1;
        for (uint32_t l = 0; l < nl; l++) bcl[l] = level_copy(r, l);
        rn_vk_buffer *st = stage_ensure(vk, r);
        if (!st) continue;
        pthread_mutex_lock(&g_zero_mu);                           // the card writes every level and layer of the copy: no zeroes owed any more (and none being written now)
        __atomic_store_n(&r->unzeroed, 0, __ATOMIC_RELEASE);
        pthread_mutex_unlock(&g_zero_mu);
        vk->CmdCopyImageToBuffer(cb, r->img, VK_IMAGE_LAYOUT_GENERAL, st->buf, nl, bcl);
        r->gpudirty = 0;
        done++;
    }
    if (done) {
        VkMemoryBarrier hb = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .dstAccessMask = VK_ACCESS_HOST_READ_BIT};
        vk->CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &hb, 0, NULL, 0, NULL);
    }
}
// Render passes do not read their targets back: the host copy is only needed when the host asks for the pixels (rn_vk_image_staging), and a full-image copy after every pass was
// a large part of the card time of a compositor frame. The image is marked and read back when the host looks at it.
static void images_mark_gpu(rn_vk_image *const *im, unsigned n) {
    for (unsigned i = 0; i < n; i++) { rn_vk_image *r = im[i]->base ? im[i]->base : im[i]; if (!r->hostmem && !RN_IMG_MS(r)) r->gpudirty = 1; }
}
// Copies recorded into the open batch (blits, textures over buffers): they run on the card in order with the batch's passes and dispatches, so nothing has to be submitted and
// waited for. batch_cb: the batch's command buffer, begun if it is not recording yet; call it under the batch lock; VK_NULL_HANDLE when there is no open batch.
// A batch's command buffer has just begun: its first command is the timestamp its card time is measured from (rn_vk_gpu_span).
static void batch_started(rn_vk *vk, VkCommandBuffer cb) {
    vk->brec = 1;
    if (!vk->spq) {
        VkQueryPoolCreateInfo qpi = {.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, .queryType = VK_QUERY_TYPE_TIMESTAMP, .queryCount = 2};
        if (vk->CreateQueryPool(vk->dev, &qpi, NULL, &vk->spq) != VK_SUCCESS) vk->spq = VK_NULL_HANDLE;
        if (!vk->tsPeriod) { VkPhysicalDeviceProperties pr; vk->GetPhysicalDeviceProperties(vk->pd, &pr); vk->tsPeriod = pr.limits.timestampPeriod; }
    }
    if (vk->spq) { vk->CmdResetQueryPool(cb, vk->spq, 0, 2); vk->CmdWriteTimestamp(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, vk->spq, 0); }
    if (getenv("RN_HOSTINV")) {   // off by default (it cost Face Tracking and Super Resolution about 15%, and did not change the Feature Matching failures): what the CPU wrote since the last batch, into VRAM through the BAR too, past the card's caches: they may hold the old lines of the same addresses
        VkMemoryBarrier hb = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_HOST_WRITE_BIT, .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_UNIFORM_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT};
        vk->CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_HOST_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &hb, 0, NULL, 0, NULL);
    }
}
static VkCommandBuffer batch_cb(rn_vk *vk) {
    if (vk->bopen <= 0) return VK_NULL_HANDLE;
    if (!vk->rcb) {
        VkCommandBufferAllocateInfo cba = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = vk->pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
        if (vk->AllocateCommandBuffers(vk->dev, &cba, &vk->rcb) != VK_SUCCESS) { vk->rcb = VK_NULL_HANDLE; return VK_NULL_HANDLE; }
    }
    if (!vk->brec) {
        vk->ResetCommandBuffer(vk->rcb, 0);
        VkCommandBufferBeginInfo cbb = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
        if (vk->BeginCommandBuffer(vk->rcb, &cbb) != VK_SUCCESS) return VK_NULL_HANDLE;
        batch_started(vk, vk->rcb);
    }
    return vk->rcb;
}
// A rectangle of an image from or to the rows of a buffer: to_image copies the rows into the image, else the image into the rows (the bytes between rows are left alone).
// Returns 0 when recorded, else nonzero and the caller takes the host path: no open batch, or a shape a buffer-image copy cannot express.
// Whether the card can copy between this rectangle and the buffer's rows inside a batch (rn_vk_batch_image_buffer).
static int image_buffer_fits_any(rn_vk *vk, rn_vk_image *im, rn_vk_buffer *buf, uint64_t off, size_t bpr, uint32_t x, uint32_t y, uint32_t w, uint32_t h);
static int image_buffer_fits(rn_vk *vk, rn_vk_image *im, rn_vk_buffer *buf, uint64_t off, size_t bpr, uint32_t x, uint32_t y, uint32_t w, uint32_t h) {
    if (!cbatch_on()) return 0;
    return image_buffer_fits_any(vk, im, buf, off, bpr, x, y, w, h);
}
static int image_buffer_fits_level0(rn_vk *vk, rn_vk_image *im, rn_vk_buffer *buf, uint64_t off, size_t bpr, uint32_t x, uint32_t y, uint32_t w, uint32_t h) {
    if (!vk || !im || !buf) return 0;
    if (im->base || im->hostmem || RN_IMG_MS(im) || im->array || im->d > 1 || !im->texel) return 0;
    return w && h && x + w <= im->w && y + h <= im->h && !(off % 4) && !(off % im->texel) && !(bpr % im->texel) && bpr >= (size_t)w * im->texel && off + bpr * (h - 1) + (size_t)w * im->texel <= buf->size;
}
static int image_buffer_fits_any(rn_vk *vk, rn_vk_image *im, rn_vk_buffer *buf, uint64_t off, size_t bpr, uint32_t x, uint32_t y, uint32_t w, uint32_t h) {
    if (!vk || !im || !buf) return 0;
    {   // RN_IBF_LOG: why a texture over a buffer takes the host path
        static int lg = -1; static int said; if (lg < 0) lg = getenv("RN_IBF_LOG") != NULL;
        const int ok = im->levels <= 1 && image_buffer_fits_level0(vk, im, buf, off, bpr, x, y, w, h);
        if (lg && !ok && said++ < 200) fprintf(stderr, "rnibf %ux%u texel %u base %d hostmem %d ms %d array %d d %u levels %u stage %d off %llu bpr %zu bufsize %zu rect %u,%u %ux%u\n", im->w, im->h, im->texel, im->base != NULL, im->hostmem, RN_IMG_MS(im) ? 1 : 0, im->array, im->d, im->levels, im->stage != NULL, (unsigned long long)off, bpr, buf->size, x, y, w, h);
    }
    return im->levels <= 1 && image_buffer_fits_level0(vk, im, buf, off, bpr, x, y, w, h);
}
// A new image that will be filled from a buffer by the card before every use: its zeroed host copy need not be uploaded. Returns 0 when the card path will take the whole image,
// else nonzero and the caller fills the host copy as before. The image must not be known to any other thread yet.
int rn_vk_image_skip_upload(rn_vk *vk, rn_vk_image *im, rn_vk_buffer *buf, uint64_t off, size_t bpr) {
    if (!im || !image_buffer_fits(vk, im, buf, off, bpr, 0, 0, im->w, im->h)) return 1;
    im->dirty = 0;
    return 0;
}
int rn_vk_batch_image_buffer(rn_vk *vk, rn_vk_image *im, rn_vk_buffer *buf, uint64_t off, size_t bpr, uint32_t x, uint32_t y, uint32_t w, uint32_t h, int to_image) {
    if ((!cbatch_on() && (!vk || !vk->bopen)) || !image_buffer_fits_any(vk, im, buf, off, bpr, x, y, w, h)) return 1;
    batch_lock();
    VkCommandBuffer cb = batch_cb(vk);
    if (!cb) { batch_unlock(); return 1; }
    g_readback_vk = vk;
    batch_hold(vk, im);
    rn_vk_image *one[1] = {im};
    images_in(vk, cb, one, 1);                                   // the layout, and host writes not uploaded yet
    VkMemoryBarrier in = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_HOST_WRITE_BIT,
                          .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT};
    vk->CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT | VK_PIPELINE_STAGE_HOST_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &in, 0, NULL, 0, NULL);
    VkBufferImageCopy bc = level_copy(im, 0);
    bc.bufferOffset = off; bc.bufferRowLength = (uint32_t)(bpr / im->texel);
    bc.imageOffset = (VkOffset3D){(int32_t)x, (int32_t)y, 0}; bc.imageExtent = (VkExtent3D){w, h, 1};
    if (to_image) { vk->CmdCopyBufferToImage(cb, buf->buf, im->img, VK_IMAGE_LAYOUT_GENERAL, 1, &bc); images_mark_gpu(one, 1); }
    else vk->CmdCopyImageToBuffer(cb, im->img, VK_IMAGE_LAYOUT_GENERAL, buf->buf, 1, &bc);
    buf_barrier_out(vk, cb);
    batch_unlock();
    return 0;
}
// The same for a buffer over host pages (rn_vk_buffer_from_host), also in a process that does not batch its dispatches (WindowServer): the copy is recorded in the open batch.
// RADV copies between an image and a buffer with a shader that reads or writes the buffer one texel at a time. In host memory, which the card does not cache, every texel is then a PCIe transaction
// of its own: the luma plane of a 2560x1440 picture has one byte per texel, and Discord's screen share converts 60 pictures a second into such planes (2026-12-23). Through a buffer in VRAM the
// shader works in the card's memory and the bytes cross the bus as one buffer copy. Whole rows only: the padding at the end of a row is copied too. Switch /Users/Shared/rednavi-nobounce.
// Call under the batch lock, before the command buffer is taken. NULL: copy directly. Two copies in one batch may share the buffer: the barrier at the start of each orders them.
static int g_sw_nobounce = -1;
static rn_vk_buffer *bounce_for(rn_vk *vk, const rn_vk_image *im, size_t bpr, uint32_t x, uint32_t w, uint32_t h, size_t *offOut, int *reusedOut) {
    const size_t row = (size_t)w * im->texel, bytes = bpr * h;
    if (offOut) *offOut = 0;
    if (reusedOut) *reusedOut = 0;
    // Allow video row padding (e.g. 4K 10-bit x420 has row=7680, bpr=8000 -> bpr-row=320) up to 4096 bytes.
    if (bpr < row || bpr - row >= 4096 || bytes < (256u << 10) || bytes > (64u << 20) || rn_switch(&g_sw_nobounce, "/Users/Shared/rednavi-nobounce")) return NULL;
    const size_t aligned = (vk->bounceOff + 255u) & ~(size_t)255u;
    const size_t need = aligned + bytes;
    if (need <= (64u << 20) && need > vk->bounceWant) vk->bounceWant = need;   // grow up to 64 MB so multi-plane frames (Y+UV = 26 MB) get disjoint offsets on the next batch
    else if (bytes > vk->bounceWant) vk->bounceWant = bytes;
    if (vk->bounce && vk->bounce->size < vk->bounceWant && vk->bounceOff == 0) { rn_vk_buffer_destroy(vk, vk->bounce); vk->bounce = NULL; }
    if (!vk->bounce) vk->bounce = rn_vk_buffer_create_device(vk, vk->bounceWant);
    if (!vk->bounce || vk->bounce->size < bytes) return NULL;
    if (!offOut) return vk->bounce;
    if (aligned + bytes <= vk->bounce->size) {
        *offOut = aligned;
        vk->bounceOff = aligned + bytes;
    } else {
        *offOut = 0;
        if (reusedOut) *reusedOut = 1;
        vk->bounceOff = vk->bounce->size;
    }
    return vk->bounce;
}
int rn_vk_batch_host_copy(rn_vk *vk, rn_vk_image *im, rn_vk_buffer *buf, uint64_t off, size_t bpr, uint32_t x, uint32_t y, uint32_t w, uint32_t h, int to_image) {
    if (!image_buffer_fits_level0(vk, im, buf, off, bpr, x, y, w, h)) return 1;
    batch_lock();
    size_t viaOff = 0; int viaReused = 0;
    rn_vk_buffer *via = bounce_for(vk, im, bpr, x, w, h, &viaOff, &viaReused);
    VkCommandBuffer cb = batch_cb(vk);
    if (!cb) { batch_unlock(); return 1; }
    g_readback_vk = vk;
    batch_hold(vk, im);
    rn_vk_image *one[1] = {im};
    images_in(vk, cb, one, 1);                                   // the layout, and host writes not uploaded yet
    VkBufferImageCopy bc = level_copy(im, 0);
    bc.bufferOffset = via ? viaOff : off; bc.bufferRowLength = (uint32_t)(bpr / im->texel);
    bc.imageOffset = (VkOffset3D){(int32_t)x, (int32_t)y, 0}; bc.imageExtent = (VkExtent3D){w, h, 1};
    const VkBufferCopy span = {.srcOffset = to_image ? off : viaOff, .dstOffset = to_image ? viaOff : off, .size = bpr * (h - 1) + (size_t)w * im->texel};
    const VkMemoryBarrier mid = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT};
    const VkMemoryBarrier in = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_HOST_WRITE_BIT,
                                .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT};
    if (via && to_image) {
        if (viaReused) {
            const VkMemoryBarrier rw = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT, .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT};
            vk->CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &rw, 0, NULL, 0, NULL);
        } else {
            const VkMemoryBarrier hb = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_HOST_WRITE_BIT, .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT};
            vk->CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_HOST_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &hb, 0, NULL, 0, NULL);
        }
        vk->CmdCopyBuffer(cb, buf->buf, via->buf, 1, &span);
        VkImageMemoryBarrier preImg = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
            .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
            .oldLayout = VK_IMAGE_LAYOUT_GENERAL,
            .newLayout = VK_IMAGE_LAYOUT_GENERAL,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = im->img,
            .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, im->levels ? im->levels : 1u, 0, RN_IMG_LAYERS(im)},
        };
        vk->CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                               VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &mid, 0, NULL, 1, &preImg);
        vk->CmdCopyBufferToImage(cb, via->buf, im->img, VK_IMAGE_LAYOUT_GENERAL, 1, &bc);
        images_mark_gpu(one, 1);
    } else {
        vk->CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT | VK_PIPELINE_STAGE_HOST_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &in, 0, NULL, 0, NULL);
        if (to_image) { vk->CmdCopyBufferToImage(cb, buf->buf, im->img, VK_IMAGE_LAYOUT_GENERAL, 1, &bc); images_mark_gpu(one, 1); }
        else vk->CmdCopyImageToBuffer(cb, im->img, VK_IMAGE_LAYOUT_GENERAL, via ? via->buf : buf->buf, 1, &bc);
        if (via && !to_image) {
            vk->CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &mid, 0, NULL, 0, NULL);
            vk->CmdCopyBuffer(cb, via->buf, buf->buf, 1, &span);
        }
    }
    if (to_image) {
        VkImageMemoryBarrier imb = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
            .dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT,
            .oldLayout = VK_IMAGE_LAYOUT_GENERAL,
            .newLayout = VK_IMAGE_LAYOUT_GENERAL,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = im->img,
            .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, im->levels ? im->levels : 1u, 0, RN_IMG_LAYERS(im)},
        };
        vk->CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT,
                               VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
                               0, 0, NULL, 0, NULL, 1, &imb);
    } else {
        buf_barrier_out(vk, cb);
    }
    batch_unlock();
    return 0;
}
// A texture over a buffer: the whole image.
int rn_vk_image_buffer_copy(rn_vk *vk, rn_vk_image *im, rn_vk_buffer *buf, uint64_t off, size_t bpr, int to_image) {
    return im ? rn_vk_batch_image_buffer(vk, im, buf, off, bpr, 0, 0, im->w, im->h, to_image) : 1;
}
// Buffer to buffer, or a fill (src NULL). Host-visible buffers with nothing recorded are left to the caller (nonzero): the CPU does them without a submit, unless it would read VRAM.
static int batch_buf_op(rn_vk *vk, const buf_op *op) {
    if (!cbatch_on() || !op->size) return 1;
    batch_lock();
    const int host = op->dst->map && (op->fill || (op->src->map && !rn_vk_buffer_slow_read(op->src, op->size)));
    VkCommandBuffer cb = host && !vk->brec ? VK_NULL_HANDLE : batch_cb(vk);
    if (cb) record_buf_op(vk, cb, op);
    batch_unlock();
    return cb ? 0 : 1;
}
int rn_vk_batch_buffer_copy(rn_vk *vk, rn_vk_buffer *src, uint64_t soff, rn_vk_buffer *dst, uint64_t doff, uint64_t size) {
    if (!vk || !src || !dst || !src->buf || !dst->buf || soff + size > src->size || doff + size > dst->size) return 1;
    if (src->buf == dst->buf && soff < doff + size && doff < soff + size) return 1;      // vkCmdCopyBuffer does not allow overlapping ranges
    const buf_op op = {.src = src, .dst = dst, .soff = soff, .doff = doff, .size = size};
    return batch_buf_op(vk, &op);
}
int rn_vk_batch_buffer_fill(rn_vk *vk, rn_vk_buffer *dst, uint64_t off, uint64_t size, uint32_t value) {
    if (!vk || !dst || !dst->buf || off + size > dst->size || ((off | size) & 3)) return 1;
    const buf_op op = {.fill = 1, .dst = dst, .doff = off, .size = size, .value = value};
    return batch_buf_op(vk, &op);
}
static rn_vk_buffer *host_image_buffer(rn_vk *vk, rn_vk_image *im);
static int copy_region_compat(const rn_vk_image *src, const rn_vk_image *dst) {
    if (src->fmt == dst->fmt) return 1;
    if (src->texel != dst->texel || !src->texel) return 0;
    const VkFormat a = src->fmt, b = dst->fmt;
    if ((a == VK_FORMAT_B8G8R8A8_UNORM && b == VK_FORMAT_B8G8R8A8_SRGB) || (a == VK_FORMAT_B8G8R8A8_SRGB && b == VK_FORMAT_B8G8R8A8_UNORM)) return 1;
    if ((a == VK_FORMAT_R8G8B8A8_UNORM && b == VK_FORMAT_R8G8B8A8_SRGB) || (a == VK_FORMAT_R8G8B8A8_SRGB && b == VK_FORMAT_R8G8B8A8_UNORM)) return 1;
    if ((a == VK_FORMAT_R8_UNORM && b == VK_FORMAT_R8_SRGB) || (a == VK_FORMAT_R8_SRGB && b == VK_FORMAT_R8_UNORM)) return 1;
    if ((a == VK_FORMAT_R8G8_UNORM && b == VK_FORMAT_R8G8_SRGB) || (a == VK_FORMAT_R8G8_SRGB && b == VK_FORMAT_R8G8_UNORM)) return 1;
    return src->color && dst->color;
}
// A rectangle between two images inside the open batch; nonzero: no open batch (the caller takes the host path).
int rn_vk_batch_image_region(rn_vk *vk, rn_vk_image *src, rn_vk_image *dst, uint32_t sx, uint32_t sy, uint32_t dx, uint32_t dy, uint32_t w, uint32_t h) {
    if (!vk || !src || !dst || src->array || dst->array || src->d > 1 || dst->d > 1) return 1;
    rn_vk_image *sroot = src->base ? src->base : src, *droot = dst->base ? dst->base : dst;
    if ((sroot == droot && src->blevel == dst->blevel && src->bslice == dst->bslice) || RN_IMG_MS(sroot) || RN_IMG_MS(droot) || !copy_region_compat(src, dst)) return 1;
    if (sx + w > src->w || sy + h > src->h || dx + w > dst->w || dy + h > dst->h) return 1;
    if (sroot->hostmem != droot->hostmem) {
        if (src->blevel || dst->blevel || src->bslice || dst->bslice) return 1;
        rn_vk_image *host = sroot->hostmem ? sroot : droot, *card = sroot->hostmem ? droot : sroot;
        const uint32_t hx = sroot->hostmem ? sx : dx, hy = sroot->hostmem ? sy : dy;
        const uint32_t cx = sroot->hostmem ? dx : sx, cy = sroot->hostmem ? dy : sy;
        const uint64_t off = (uint64_t)hy * host->hostpitch + (uint64_t)hx * host->texel;
        batch_lock();
        if (vk->bopen <= 0) { batch_unlock(); return 1; }
        rn_vk_buffer *hb = host_image_buffer(vk, host);
        if (!hb || !image_buffer_fits_level0(vk, card, hb, off, host->hostpitch, cx, cy, w, h)) { batch_unlock(); return 1; }
        if (sroot->hostmem && cx == 0 && cy == 0 && w == card->w && h == card->h && card->d <= 1 && !card->array && (card->levels <= 1 || (!card->initialized && card->unzeroed))) {
            card->dirty = 0; __atomic_store_n(&card->unzeroed, 0, __ATOMIC_RELEASE);
        }
        batch_hold(vk, host);
        batch_unlock();
        return rn_vk_batch_host_copy(vk, card, hb, off, host->hostpitch, cx, cy, w, h, sroot->hostmem);
    }
    if (sroot->hostmem && droot->hostmem) return 1;
    batch_lock();
    int rc = 1;
    if (vk->bopen > 0 && batch_cb(vk)) { g_readback_vk = vk; rc = rn_vk_image_copy_region(vk, src, dst, sx, sy, dx, dy, w, h); }
    batch_unlock();
    return rc;
}
// Constant data of a dispatch (Metal setBytes), copied into host buffers that are reused: a buffer of its own for every binding, kept alive until the batch had run, filled
// the buffer cache and made most dispatches allocate memory in the kernel (Geekbench's Particle Physics went from 9000 to 234 frames per second, 2026-11-26).
// rn_vk_batch_bytes_begin comes before the bindings of a dispatch: with nothing recorded, no work still reads the data and the space starts over. rn_vk_batch_bytes: 0 and the
// buffer and offset of the copy, nonzero when the caller has to make its own buffer (no batch, or no room).
void rn_vk_batch_bytes_begin(rn_vk *vk) {
    if (!vk) return;
    batch_lock();
    if (vk->bopen > 0 && !vk->brec) { for (unsigned i = 0; i < vk->narena; i++) vk->arena[i].used = vk->arena[i].sent = 0; vk->acur = 0; vk->apos = 0; }
    batch_unlock();
}
int rn_vk_batch_bytes(rn_vk *vk, const void *data, size_t len, rn_vk_buffer **buf, uint64_t *off) {
    if (!vk || !cbatch_on() || !len) return 1;
    int rc = 1;
    batch_lock();
    if (vk->bopen <= 0) goto out;
    const size_t align = vk->storageAlign > 256 ? vk->storageAlign : 256;
    while (vk->acur < vk->narena && vk->apos + len > vk->arena[vk->acur].size) { vk->acur++; vk->apos = 0; }
    if (vk->acur >= vk->narena) {
        if (vk->narena >= 64) goto out;
        const size_t size = len > (1u << 20) ? len : (1u << 20);
        // In CPU-visible VRAM outside WindowServer: every dispatch reads its constants from here, and a read over PCIe costs microseconds at the start of each wave.
        rn_vk_buffer *b = strcmp(getprogname(), "WindowServer") && !getenv("RN_ARENA_HOST") ? rn_vk_buffer_create_vram(vk, size) : NULL;
        if (!b) b = rn_vk_buffer_create(vk, size);
        if (!b) goto out;
        vk->arena[vk->narena].b = b; vk->arena[vk->narena].size = size; vk->arena[vk->narena].ram = b->vram ? malloc(size) : NULL; vk->arena[vk->narena].used = vk->arena[vk->narena].sent = 0;
        vk->acur = vk->narena++; vk->apos = 0;
    }
    __atomic_fetch_add(&rn_vk_bytesstat[0], 1, __ATOMIC_RELAXED); __atomic_fetch_add(&rn_vk_bytesstat[1], len, __ATOMIC_RELAXED);
    memcpy((vk->arena[vk->acur].ram ? vk->arena[vk->acur].ram : (uint8_t *)rn_vk_buffer_contents(vk->arena[vk->acur].b)) + vk->apos, data, len);
    vk->arena[vk->acur].used = vk->apos + len;
    *buf = vk->arena[vk->acur].b; *off = vk->apos;
    vk->apos = (vk->apos + len + align - 1) / align * align;
    rc = 0;
out:
    batch_unlock();
    return rc;
}
static void image_readback_now(rn_vk *vk, rn_vk_image *r) {
    VkCommandBuffer cb = VK_NULL_HANDLE; VkFence fence = VK_NULL_HANDLE;
    VkCommandBufferAllocateInfo cba = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = vk->pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
    if (vk->AllocateCommandBuffers(vk->dev, &cba, &cb) != VK_SUCCESS) return;
    VkCommandBufferBeginInfo cbb = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    VkFenceCreateInfo fci = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    rn_vk_image *one[1] = {r};
    if (vk->BeginCommandBuffer(cb, &cbb) == VK_SUCCESS) {
        images_out(vk, cb, one, 1);                                  // clears gpudirty
        if (vk->EndCommandBuffer(cb) == VK_SUCCESS && vk->CreateFence(vk->dev, &fci, NULL, &fence) == VK_SUCCESS) {
            VkSubmitInfo si = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cb};
            if (rn_qsubmit(vk, vk->queue, 1, &si, fence) == VK_SUCCESS) vk->WaitForFences(vk->dev, 1, &fence, VK_TRUE, 8000000000ull);
        }
    }
    if (fence) vk->DestroyFence(vk->dev, fence, NULL);
    vk->FreeCommandBuffers(vk->dev, vk->pool, 1, &cb);
}
// Debug aid for a pass capture: reads the image back from the card into a scratch buffer and compares it with the host copy it was uploaded from. 0 when compared (ndiff = bytes that differ,
// first = offset of the first), 1 when not (a view, an image over host memory, a host copy not uploaded yet, or the card's own newer data).
// The host copy at the last recorded upload and at its submit (only while a capture ran; NULL otherwise).
int rn_vk_image_hist(rn_vk_image *im, const uint8_t **rec, const uint8_t **sub, const uint8_t **aft) {
    *rec = *sub = *aft = NULL;
    if (!im || im->base || !im->recn) return 1;
    *rec = im->rec; *sub = im->sub; *aft = im->aftok ? im->aft : NULL; return 0;
}
int rn_vk_image_verify(rn_vk *vk, rn_vk_image *im, size_t *ndiff, size_t *first, uint8_t **host, uint8_t **card) {
    *ndiff = 0; *first = 0; if (host) *host = NULL; if (card) *card = NULL;
    if (!im || im->base || im->hostmem || !im->stage || !im->img) return 1;
    int rc = 1;
    batch_lock();
    batch_flush(vk);
    if (!im->dirty && !im->gpudirty && im->initialized) {
        const size_t bytes = (size_t)im->w * im->h * im->d * im->texel;
        rn_vk_buffer *tmp = rn_vk_buffer_create(vk, bytes);
        VkCommandBuffer cb = VK_NULL_HANDLE; VkFence fence = VK_NULL_HANDLE;
        VkCommandBufferAllocateInfo cba = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = vk->pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
        VkCommandBufferBeginInfo cbb = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
        VkFenceCreateInfo fci = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        if (tmp && vk->AllocateCommandBuffers(vk->dev, &cba, &cb) == VK_SUCCESS) {
            if (vk->BeginCommandBuffer(cb, &cbb) == VK_SUCCESS) {
                VkBufferImageCopy bc = level_copy(im, 0);
                vk->CmdCopyImageToBuffer(cb, im->img, VK_IMAGE_LAYOUT_GENERAL, tmp->buf, 1, &bc);
                VkMemoryBarrier hb = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .dstAccessMask = VK_ACCESS_HOST_READ_BIT};
                vk->CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &hb, 0, NULL, 0, NULL);
                if (vk->EndCommandBuffer(cb) == VK_SUCCESS && vk->CreateFence(vk->dev, &fci, NULL, &fence) == VK_SUCCESS) {
                    VkSubmitInfo si = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cb};
                    if (rn_qsubmit(vk, vk->queue, 1, &si, fence) == VK_SUCCESS && vk->WaitForFences(vk->dev, 1, &fence, VK_TRUE, 8000000000ull) == VK_SUCCESS) {
                        stage_zero(im);
                        const uint8_t *a = rn_vk_buffer_contents(im->stage), *b = rn_vk_buffer_contents(tmp);
                        size_t n = 0, f = 0;
                        for (size_t k = 0; k < bytes; k++) if (a[k] != b[k]) { if (!n) f = k; n++; }
                        *ndiff = n; *first = f; rc = 0;
                        if (n && host && card) {        // copies of both, for the caller to look at (and free)
                            *host = malloc(bytes); *card = malloc(bytes);
                            if (*host && *card) { memcpy(*host, a, bytes); memcpy(*card, b, bytes); } else { free(*host); free(*card); *host = *card = NULL; }
                        }
                    }
                }
            }
            if (fence) vk->DestroyFence(vk->dev, fence, NULL);
            vk->FreeCommandBuffers(vk->dev, vk->pool, 1, &cb);
        }
        if (tmp) rn_vk_buffer_destroy(vk, tmp);
    }
    batch_unlock();
    return rc;
}

// A dispatch inside an open batch (a Metal command buffer being committed) is recorded into the batch's command buffer after the work before it, with a descriptor set of its own
// from the batch's pool, instead of a submit and a wait of its own: Geekbench's compute workloads are thousands of small dispatches, and each one cost a round trip to the card
// with the card idle in between. The images it writes are read back only when the host asks for them, as for render passes. Returns -1 when no batch is open (the caller submits
// the dispatch alone). On by default, except in WindowServer (not tried there yet); RN_CBATCH=0 or 1 in the environment, or the file /Users/Shared/rednavi-nocbatch, decide otherwise.
// A batch is submitted after RN_BATCH_DISPATCHES dispatches, so that a long Metal command buffer stays well within the fence wait.
static int dispatch_batched(rn_vk *vk, rn_vk_compute *c, const rn_vk_arg *args, const void *push, const region *regs, unsigned nregs, rn_vk_image *const *use, unsigned nuse) {
    if (!cbatch_on()) return -1;
    batch_lock();
    if (vk->bopen <= 0) { batch_unlock(); return -1; }
    int rc = 2;
    VkPipeline pipes[8];
    if (nregs > 8) { rc = 5; goto out; }
    for (unsigned i = 0; i < nregs; i++) if (!(pipes[i] = pipeline_for(vk, c, regs[i].local))) { rc = 5; goto out; }
    uint32_t cnt[5] = {0, 0, 0, 0, 0};
    for (unsigned i = 0; i < c->nbind; i++) {
        const unsigned k = c->kinds[i];
        cnt[k == RN_VK_BUFFER ? 0 : k == RN_VK_SAMPLED_IMAGE ? 1 : k == RN_VK_STORAGE_IMAGE ? 2 : k == RN_VK_INPUT_ATTACHMENT ? 4 : 3]++;
    }
    {   // the batch's descriptor pool (shared with render passes): submitted first when it has no room left, rebuilt larger when one dispatch does not fit an empty one.
        // With nothing recorded, the sets in it belong to batches that have run (batch_flush zeroes the counts, not the pool): it is reset, as a render pass does.
        if (!vk->brec && vk->rpool) { vk->ResetDescriptorPool(vk->dev, vk->rpool, 0); vk->rpoolUsedSets = 0; memset(vk->rpoolUsed, 0, sizeof(vk->rpoolUsed)); }
        int room = vk->rpool && vk->rpoolUsedSets + 1 <= vk->rpoolSets;
        for (int k = 0; k < 5 && room; k++) if (vk->rpoolUsed[k] + cnt[k] > vk->rpoolCnt[k]) room = 0;
        if (!room && vk->brec) { const int fr = batch_flush(vk); if (fr) { rc = fr; goto out; } }
        if (!room) {
            int fits = vk->rpool && vk->rpoolSets >= 4 * RN_BATCH_DISPATCHES;
            for (int k = 0; k < 5 && fits; k++) if (cnt[k] > vk->rpoolCnt[k]) fits = 0;
            if (fits) vk->ResetDescriptorPool(vk->dev, vk->rpool, 0);
            else {
                static const VkDescriptorType ty[5] = {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, VK_DESCRIPTOR_TYPE_SAMPLER, VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT};
                if (vk->rpool) vk->DestroyDescriptorPool(vk->dev, vk->rpool, NULL);
                vk->rpool = VK_NULL_HANDLE;
                VkDescriptorPoolSize bigps[5]; uint32_t bigCnt[5];
                for (int k = 0; k < 5; k++) { const uint32_t most = (k == 0 || k == 1) ? 8192u : 4096u; bigCnt[k] = cnt[k] * 2 > most ? cnt[k] * 2 : most; bigps[k] = (VkDescriptorPoolSize){ty[k], bigCnt[k]}; }
                const uint32_t bigSets = vk->rpoolSets > 4 * RN_BATCH_DISPATCHES ? vk->rpoolSets : 4 * RN_BATCH_DISPATCHES;
                VkDescriptorPoolCreateInfo dpi = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = bigSets, .poolSizeCount = 5, .pPoolSizes = bigps};
                if (vk->CreateDescriptorPool(vk->dev, &dpi, NULL, &vk->rpool) != VK_SUCCESS) { vk->rpool = VK_NULL_HANDLE; vk->rpoolSets = 0; goto out; }
                vk->rpoolSets = bigSets;
                for (int k = 0; k < 5; k++) vk->rpoolCnt[k] = bigCnt[k];
            }
            vk->rpoolUsedSets = 0; memset(vk->rpoolUsed, 0, sizeof(vk->rpoolUsed));
        }
    }
    VkDescriptorSet set;
    {
        VkDescriptorSetAllocateInfo dsa = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool = vk->rpool, .descriptorSetCount = 1, .pSetLayouts = &c->dsl};
        if (vk->AllocateDescriptorSets(vk->dev, &dsa, &set) != VK_SUCCESS) goto out;
        vk->rpoolUsedSets += 1;
        for (int k = 0; k < 5; k++) vk->rpoolUsed[k] += cnt[k];
    }
    VkDescriptorBufferInfo bi[RN_VK_MAX_BINDINGS];
    VkDescriptorImageInfo ii[RN_VK_MAX_BINDINGS];
    VkWriteDescriptorSet w[RN_VK_MAX_BINDINGS];
    rn_vk_image *up[2 * RN_VK_MAX_BINDINGS + RN_BL_USE_MAX], *down[RN_VK_MAX_BINDINGS];
    unsigned nup = 0, ndown = 0;
    store_proxies sp = {.n = 0};
    {
        const int fr = fill_writes(vk, c->nbind, c->kinds, c->binds, c->statics, args, set, VK_NULL_HANDLE, bi, ii, w, up, &nup, down, &ndown, &sp, NULL);
        if (fr) { rc = fr; goto out; }
    }
    for (unsigned i = 0; i < sp.n; i++) up[nup++] = sp.proxy[i];
    for (unsigned i = 0; i < nuse; i++) up[nup++] = use[i];
    if (c->nbind) vk->UpdateDescriptorSets(vk->dev, c->nbind, w, 0, NULL);
    if (!vk->rcb) {
        VkCommandBufferAllocateInfo cba = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = vk->pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
        if (vk->AllocateCommandBuffers(vk->dev, &cba, &vk->rcb) != VK_SUCCESS) { vk->rcb = VK_NULL_HANDLE; goto out; }
    }
    VkCommandBuffer cb = vk->rcb;
    if (!vk->brec) {
        vk->ResetCommandBuffer(cb, 0);
        VkCommandBufferBeginInfo cbb = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
        if (vk->BeginCommandBuffer(cb, &cbb) != VK_SUCCESS) goto out;
        batch_started(vk, vk->rcb);
    }
    g_readback_vk = vk;
    for (unsigned i = 0; i < nup; i++) batch_hold(vk, up[i]);
    images_in(vk, cb, up, nup);
    store_proxies_blit(vk, cb, &sp, 1);
    {   // everything recorded before (passes, copies, fills, dispatches) and the host's writes before the submit are visible to the shader
        VkMemoryBarrier in = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_HOST_WRITE_BIT,
                              .dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_UNIFORM_READ_BIT};
        vk->CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT | VK_PIPELINE_STAGE_HOST_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &in, 0, NULL, 0, NULL);
    }
    int pq = -1;
    if (rn_switch(&g_sw_prof, "/Users/Shared/rednavi-prof") && vk->nq < 256) {
        if (!vk->qp) {
            VkQueryPoolCreateInfo qpi = {.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, .queryType = VK_QUERY_TYPE_TIMESTAMP, .queryCount = 512};
            if (vk->CreateQueryPool(vk->dev, &qpi, NULL, &vk->qp) != VK_SUCCESS) vk->qp = VK_NULL_HANDLE;
            VkPhysicalDeviceProperties pr; vk->GetPhysicalDeviceProperties(vk->pd, &pr); vk->tsPeriod = pr.limits.timestampPeriod;
        }
        if (vk->qp) {
            pq = (int)vk->nq++;
            {   // RN_PROF_SHAPE: one line per kernel and dispatch shape (threads per group, groups)
                static int shape = -1; if (shape < 0) shape = getenv("RN_PROF_SHAPE") != NULL;
                char nm[120];
                if (shape && nregs) snprintf(nm, sizeof nm, "%.60s %ux%ux%u/%ux%ux%u", rn_vk_prof_name ? rn_vk_prof_name : "?", regs[0].local[0], regs[0].local[1], regs[0].local[2], regs[0].groups[0], regs[0].groups[1], regs[0].groups[2]);
                else snprintf(nm, sizeof nm, "%s", rn_vk_prof_name ? rn_vk_prof_name : "?");
                vk->qrec[pq].kernel = prof_slot(nm);
            }
            memset(vk->qrec[pq].mem, 0, sizeof(vk->qrec[pq].mem));
            for (unsigned i = 0; i < c->nbind; i++) if (c->kinds[i] == RN_VK_BUFFER && args[i].buffer) vk->qrec[pq].mem[args[i].buffer->vram ? 1 : args[i].buffer->dev ? 2 : 0] += args[i].buffer->size;
            vk->CmdResetQueryPool(cb, vk->qp, 2 * (uint32_t)pq, 2);
            vk->CmdWriteTimestamp(cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, vk->qp, 2 * (uint32_t)pq);
        }
    }
    vk->CmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, c->pl, 0, 1, &set, 0, NULL);
    if (c->bindless) vk->CmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, c->pl, 2, 1, &vk->bset, 0, NULL);
    for (unsigned i = 0; i < nregs; i++) {
        vk->CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pipes[i]);
        if (c->dyn) vk->CmdPushConstants(cb, c->pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(regs[i].pc), regs[i].pc);
        else if (c->push && push) vk->CmdPushConstants(cb, c->pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, c->push, push);
        vk->CmdDispatch(cb, regs[i].groups[0], regs[i].groups[1], regs[i].groups[2]);
    }
    if (pq >= 0) vk->CmdWriteTimestamp(cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, vk->qp, 2 * (uint32_t)pq + 1);
    {   // its writes are visible to whatever comes after it in the batch and to the host once the batch has run
        VkMemoryBarrier mb = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT,
                              .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT};
        vk->CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &mb, 0, NULL, 0, NULL);
    }
    store_proxies_blit(vk, cb, &sp, 0);
    for (unsigned i = 0; i < ndown; i++) batch_hold(vk, down[i]);
    images_mark_gpu(down, ndown);
    rc = 0;
    __atomic_fetch_add(&rn_vk_cbstat[0], 1, __ATOMIC_RELAXED);
    { static unsigned cap; if (!cap) { const char *e = getenv("RN_BATCH_CAP"); cap = e && atoi(e) > 0 ? (unsigned)atoi(e) : RN_BATCH_DISPATCHES; } if (++vk->bdisp >= cap) rc = batch_flush(vk); }
out:
    batch_unlock();
    return rc;
}

static int dispatch_regions(rn_vk *vk, rn_vk_compute *c, const rn_vk_arg *args, const void *push, const region *regs, unsigned nregs) {
    store_proxies_prepare(vk, c, args);
    // the images named through rn_vk_bindless_use_image for this dispatch (thread-local: the next two functions read them, then they are forgotten)
    rn_vk_image *use[RN_BL_USE_MAX]; const unsigned nuse = g_bl_use_n;
    memcpy(use, g_bl_use, nuse * sizeof(use[0])); g_bl_use_n = 0;
    { const int br = dispatch_batched(vk, c, args, push, regs, nregs, use, nuse); if (br >= 0) return br; }
    bsync(vk);
    VkDescriptorBufferInfo bi[RN_VK_MAX_BINDINGS];
    VkDescriptorImageInfo ii[RN_VK_MAX_BINDINGS];
    VkWriteDescriptorSet w[RN_VK_MAX_BINDINGS];
    rn_vk_image *up[2 * RN_VK_MAX_BINDINGS + RN_BL_USE_MAX], *down[RN_VK_MAX_BINDINGS];
    unsigned nup = 0, ndown = 0;
    store_proxies sp = {.n = 0};
    int fr = fill_writes(vk, c->nbind, c->kinds, c->binds, c->statics, args, c->ds, VK_NULL_HANDLE, bi, ii, w, up, &nup, down, &ndown, &sp, NULL);
    if (fr) return fr;
    for (unsigned i = 0; i < sp.n; i++) up[nup++] = sp.proxy[i];
    for (unsigned i = 0; i < nuse; i++) up[nup++] = use[i];
    VkPipeline pipes[8];
    if (nregs > 8) return 5;
    for (unsigned i = 0; i < nregs; i++) if (!(pipes[i] = pipeline_for(vk, c, regs[i].local))) return 5;
    vk->UpdateDescriptorSets(vk->dev, c->nbind, w, 0, NULL);
    VkCommandBufferAllocateInfo cba = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = vk->pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
    VkCommandBuffer cb;
    if (vk->AllocateCommandBuffers(vk->dev, &cba, &cb) != VK_SUCCESS) return 1;
    VkCommandBufferBeginInfo cbb = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    int rc = 2;
    VkFence fence = VK_NULL_HANDLE;
    if (vk->BeginCommandBuffer(cb, &cbb) != VK_SUCCESS) goto done;
    images_in(vk, cb, up, nup);
    store_proxies_blit(vk, cb, &sp, 1);
    VkMemoryBarrier in = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_HOST_WRITE_BIT, .dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT};
    vk->CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_HOST_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &in, 0, NULL, 0, NULL);
    vk->CmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, c->pl, 0, 1, &c->ds, 0, NULL);
    if (c->bindless) vk->CmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, c->pl, 2, 1, &vk->bset, 0, NULL);
    for (unsigned i = 0; i < nregs; i++) {
        vk->CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pipes[i]);
        if (c->dyn) vk->CmdPushConstants(cb, c->pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(regs[i].pc), regs[i].pc);
        else if (c->push && push) vk->CmdPushConstants(cb, c->pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, c->push, push);
        vk->CmdDispatch(cb, regs[i].groups[0], regs[i].groups[1], regs[i].groups[2]);
    }
    VkMemoryBarrier mb = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT, .dstAccessMask = VK_ACCESS_HOST_READ_BIT | VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT};
    vk->CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_HOST_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &mb, 0, NULL, 0, NULL);
    store_proxies_blit(vk, cb, &sp, 0);
    images_out(vk, cb, down, ndown);
    if (vk->EndCommandBuffer(cb) != VK_SUCCESS) goto done;
    VkFenceCreateInfo fci = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    if (vk->CreateFence(vk->dev, &fci, NULL, &fence) != VK_SUCCESS) goto done;
    VkSubmitInfo si = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cb};
    if (rn_qsubmit(vk, vk->queue, 1, &si, fence) != VK_SUCCESS) goto done;
    rc = vk->WaitForFences(vk->dev, 1, &fence, VK_TRUE, 8000000000ull) == VK_SUCCESS ? 0 : 3;
done:
    if (fence) vk->DestroyFence(vk->dev, fence, NULL);
    vk->FreeCommandBuffers(vk->dev, vk->pool, 1, &cb);
    return rc;
}

int rn_vk_dispatch(rn_vk *vk, rn_vk_compute *c, const rn_vk_arg *args, const void *push, const uint32_t groups[3], const uint32_t local[3]) {
    if (c->dyn) return 6;
    region r = {.local = {1, 1, 1}, .groups = {groups[0], groups[1], groups[2]}};
    if (local) memcpy(r.local, local, 12);
    return dispatch_regions(vk, c, args, push, &r, 1);
}

// The grid of threads is split the way the translator's KernelDispatch::plan does it: the full threadgroups of the dimensions, and for every dimension whose size is not a multiple of
// the threadgroup a strip of one smaller threadgroup (up to 8 regions). The shader gets the grid, the region's thread base and threadgroup base and the threadgroup grid.
int rn_vk_dispatch_threads(rn_vk *vk, rn_vk_compute *c, const rn_vk_arg *args, const uint32_t threads[3], const uint32_t tpt[3]) {
    if (!c->dyn || !threads[0] || !threads[1] || !threads[2] || !tpt[0] || !tpt[1] || !tpt[2]) return 6;
    region regs[8];
    unsigned n = 0;
    uint32_t tgg[3];
    for (int d = 0; d < 3; d++) tgg[d] = (threads[d] + tpt[d] - 1) / tpt[d];
    for (unsigned mask = 0; mask < 8; mask++) {
        region r;
        memset(&r, 0, sizeof(r));
        int nonempty = 1;
        uint32_t tbase[3] = {0, 0, 0}, gbase[3] = {0, 0, 0};
        for (int d = 0; d < 3; d++) {
            const uint32_t full = threads[d] / tpt[d], tail = threads[d] % tpt[d];
            r.local[d] = tpt[d];
            if (!(mask & (1u << d))) r.groups[d] = full;
            else if (!tail) nonempty = 0;
            else { r.local[d] = tail; r.groups[d] = 1; tbase[d] = full * tpt[d]; gbase[d] = full; }
            if (!r.groups[d]) nonempty = 0;
        }
        if (!nonempty) continue;
        memcpy(&r.pc[0], threads, 12); memcpy(&r.pc[3], tbase, 12); memcpy(&r.pc[6], gbase, 12); memcpy(&r.pc[9], tgg, 12);
        regs[n++] = r;
    }
    return dispatch_regions(vk, c, args, NULL, regs, n);
}

// ---------------------------------------------------------------------------------------------------------------------------------------- render pipelines and passes

struct rn_vk_render {
    VkShaderModule vs, fs;
    VkDescriptorSetLayout dsl[2], dsl_empty, dsl_in;     // the pipeline layout has four sets: vertex 0, fragment 1, none 2, input attachments 3 (the translator's own set for [[color(n)]])
    unsigned n_in;                                       // input attachment bindings of the fragment stage (framebuffer fetch)
    VkPipelineLayout pl;
    VkRenderPass rp;
    VkPipeline pipe;
    unsigned n[2], kinds[2][RN_VK_MAX_BINDINGS], binds[2][RN_VK_MAX_BINDINGS];
    VkSampler statics[2][RN_VK_MAX_BINDINGS];
    unsigned nt;
    int blended;                               // some colour target blends
    int depth, stencil;                        // the pass has a depth attachment (index nt), with a stencil aspect
    VkFormat fmts[8];
    unsigned nvl, vlbind[16];                  // the vertex buffer bindings the pipeline reads
    uint32_t samples;                          // samples of every attachment of its pass (1: plain images)
};

// A set layout from the bindings of one stage; the descriptors of each type are counted into `count` (buffers, sampled images, storage images, samplers).
static int make_layout(rn_vk *vk, unsigned n, const rn_vk_binding *binds, VkShaderStageFlags stage, unsigned *kinds, unsigned *bn, VkSampler *statics, uint32_t count[4], VkDescriptorSetLayout *out) {
    if (n > RN_VK_MAX_BINDINGS) return 0;
    VkDescriptorSetLayoutBinding b[RN_VK_MAX_BINDINGS];
    unsigned nb = 0;
    for (unsigned i = 0; i < n; i++) {
        kinds[i] = binds[i].kind;
        bn[i] = bind_pack(&binds[i]);
        if (binds[i].kind == RN_VK_INPUT_ATTACHMENT) continue;          // lives in set 3, see rn_vk_render_create
        const VkDescriptorType t = desc_type(binds[i].kind);
        if (!binds[i].element) b[nb++] = (VkDescriptorSetLayoutBinding){.binding = binds[i].binding, .descriptorType = t, .descriptorCount = binds[i].count > 1 ? binds[i].count : 1, .stageFlags = stage};
        count[t == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER ? 0 : t == VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE ? 1 : t == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE ? 2 : 3]++;
        if (binds[i].kind == RN_VK_STATIC_SAMPLER) {
            if (!binds[i].sampler) return 0;
            VkSamplerCreateInfo si = sampler_info(binds[i].sampler);
            if (vk->CreateSampler(vk->dev, &si, NULL, &statics[i]) != VK_SUCCESS) return 0;
        }
    }
    VkDescriptorSetLayoutCreateInfo dsl = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = nb, .pBindings = nb ? b : NULL};
    return vk->CreateDescriptorSetLayout(vk->dev, &dsl, NULL, out) == VK_SUCCESS;
}

static VkFormat render_vkformat(int f) { return vk_format(f); }
int rn_vk_image_rnfmt(const rn_vk_image *img) { if (img) for (int f = 1; f < RN_VK_FORMAT_END; f++) if (vk_format(f) == img->fmt) return f; return 0; }


// A shader of the translator carries no float-controls execution mode, so the driver may assume that no NaN occurs and compile Metal's half-precision clamp (the translator's NClamp)
// as a plain median or saturate. The anti-aliased edge of a shape divides by the half-precision width of the distance derivative, which is 0 where the edge is tangent to a pixel row:
// 0/0 is NaN, Metal's clamp turns it into 0, and without the mode the NaN reaches the target (a whole row of texels of an icon, 0xfe00 in all four channels, 2026-12-05).
// Returns a copy of the module with SignedZeroInfNanPreserve for the widths the module uses, or NULL (no change needed or not possible).
// A module-level OpUndef reads whatever the register held on the card (Metal's undefined value is zero in practice, and the translator's shaders use it for the outputs of the vertices they
// mean to throw away: path_exterior's attributes at an invalid vertex). Interpolated into a pixel of a neighbouring triangle, a NaN there became NaN coverage and the path icons (Photos, Health,
// News, Reminders) came out in strips. Every global OpUndef of a type that can have a null constant becomes OpConstantNull. /Users/Shared/rednavi-noundef turns it off.
static int undef_nullable(const uint32_t *ty, const uint32_t *spv, size_t pos0, size_t n, uint32_t id, int depth) {
    if (depth > 6) return 0;
    for (size_t pos = pos0; pos < n;) {
        const uint32_t w = spv[pos], op = w & 0xffff, wc = w >> 16;
        if (!wc || pos + wc > n) return 0;
        if (op == 54) return 0;
        if (op >= 19 && op <= 39 && wc >= 2 && spv[pos + 1] == id) {
            if (op == 20 || op == 21 || op == 22) return 1;                                           // bool, int, float
            if (op == 23 || op == 24 || op == 28) return undef_nullable(ty, spv, pos0, n, spv[pos + 2], depth + 1);   // vector, matrix, array: the element type
            if (op == 30) { for (uint32_t k = 2; k < wc; k++) if (!undef_nullable(ty, spv, pos0, n, spv[pos + k], depth + 1)) return 0; return 1; }   // struct
            return 0;
        }
        pos += wc;
    }
    return 0;
}
static uint32_t *zero_undef(const uint32_t *spv, size_t bytes) {
    static int off = -1;
    if (off < 0) off = access("/Users/Shared/rednavi-noundef", F_OK) == 0;
    if (off || !spv || bytes < 20 || (bytes & 3)) return NULL;
    const size_t n = bytes / 4;
    uint32_t *o = NULL;
    for (size_t pos = 5; pos < n;) {
        const uint32_t w = spv[pos], op = w & 0xffff, wc = w >> 16;
        if (!wc || pos + wc > n) { free(o); return NULL; }
        if (op == 54) break;
        if (op == 1 && wc == 3 && undef_nullable(NULL, spv, 5, n, spv[pos + 1], 0)) {
            if (!o) { o = malloc(bytes); if (!o) return NULL; memcpy(o, spv, bytes); }
            o[pos] = (3u << 16) | 46;                                                                  // OpConstantNull, same operands
        }
        pos += wc;
    }
    return o;
}
static uint32_t *nan_preserve(const uint32_t *spv, size_t bytes, size_t *out) {
    static int off = -1;
    if (off < 0) off = access("/Users/Shared/rednavi-nonanpreserve", F_OK) == 0;
    if (off || !spv || bytes < 20 || (bytes & 3)) return NULL;
    const size_t n = bytes / 4;
    size_t lastCap = 0, lastExt = 0, lastMode = 0, lastEntry = 0, pos = 5;
    int f16 = 0, f64 = 0, hasKhr = 0; uint32_t entry = 0;
    while (pos < n) {
        const uint32_t w = spv[pos], op = w & 0xffff, wc = w >> 16;
        if (!wc || pos + wc > n) return NULL;
        if (op == 17) { lastCap = pos + wc; if (spv[pos + 1] == 9) f16 = 1; if (spv[pos + 1] == 10) f64 = 1; if (spv[pos + 1] == 4466 || spv[pos + 1] == 6029) return NULL; }   // Float16 = 9, Float64 = 10; already float controls (SignedZeroInfNanPreserve = 4466, FloatControls2 = 6029): nothing to add
        else if (op == 10) { lastExt = pos + wc; hasKhr = 1; }                                                                                          // OpExtension
        else if (op == 15) { lastEntry = pos + wc; if (!entry) entry = spv[pos + 2]; }
        else if (op == 16) lastMode = pos + wc;
        else if (op == 54) break;                                                                       // the first function: the declarations are over
        pos += wc;
    }
    (void)f64; (void)hasKhr;
    if (!lastCap || !lastEntry || !entry) return NULL;
    // words to add: OpCapability SignedZeroInfNanPreserve (2), OpExtension "SPV_KHR_float_controls" (1 + 6 words of string), OpExecutionMode for 32 and for 16 (4 each)
    const char *ext = "SPV_KHR_float_controls";
    const size_t extWords = (strlen(ext) + 1 + 3) / 4;
    const size_t add = 2 + 1 + extWords + 4 + (f16 ? 4 : 0);
    uint32_t *o = malloc((n + add) * 4);
    if (!o) return NULL;
    size_t w = 0;
    const size_t capAt = lastCap, extAt = lastExt ? lastExt : lastCap, modeAt = lastMode ? lastMode : lastEntry;
    for (size_t i = 0; i <= n; i++) {
        if (i == capAt) { o[w++] = (2u << 16) | 17; o[w++] = 4466; }                                     // SignedZeroInfNanPreserve
        if (i == extAt) { o[w++] = ((uint32_t)(1 + extWords) << 16) | 10; memset(&o[w], 0, extWords * 4); memcpy(&o[w], ext, strlen(ext)); w += extWords; }
        if (i == modeAt) {
            o[w++] = (4u << 16) | 16; o[w++] = entry; o[w++] = 4461; o[w++] = 32;                       // OpExecutionMode %entry SignedZeroInfNanPreserve 32
            if (f16) { o[w++] = (4u << 16) | 16; o[w++] = entry; o[w++] = 4461; o[w++] = 16; }
        }
        if (i < n) o[w++] = spv[i];
    }
    *out = w * 4;
    return o;
}
rn_vk_render *rn_vk_render_create(rn_vk *vk, const rn_vk_render_desc *d) {
    if (!d->ntargets || d->ntargets > 8) return NULL;
    rn_vk_render *r = calloc(1, sizeof(*r));
    if (!r) return NULL;
    r->nt = d->ntargets;
    r->samples = d->samples > 1 ? d->samples : 1;
    if (r->samples > 1 && !(vk->sampleCounts & r->samples)) goto fail;
    uint32_t count[4] = {0, 0, 0, 0};
    VkShaderModuleCreateInfo sm = {.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = d->vs_bytes, .pCode = d->vs};
    {   uint32_t *uv = zero_undef(d->vs, d->vs_bytes); const uint32_t *vsrc = uv ? uv : d->vs;
        size_t pb = 0; uint32_t *pv = nan_preserve(vsrc, d->vs_bytes, &pb);
        sm.pCode = vsrc; sm.codeSize = d->vs_bytes;
        if (pv) { sm.codeSize = pb; sm.pCode = pv; }
        VkResult vr = vk->CreateShaderModule(vk->dev, &sm, NULL, &r->vs);
        if (vr != VK_SUCCESS && (pv || uv)) { sm.codeSize = d->vs_bytes; sm.pCode = d->vs; vr = vk->CreateShaderModule(vk->dev, &sm, NULL, &r->vs); }
        free(pv); free(uv);
        if (vr != VK_SUCCESS) goto fail; }
    if (d->fs) {                                 // no fragment module: the pipeline writes depth and stencil only
        uint32_t *uf = zero_undef(d->fs, d->fs_bytes); const uint32_t *fsrc = uf ? uf : d->fs;
        size_t pb = 0; uint32_t *pf = nan_preserve(fsrc, d->fs_bytes, &pb);
        sm.codeSize = pf ? pb : d->fs_bytes; sm.pCode = pf ? pf : fsrc;
        VkResult vr = vk->CreateShaderModule(vk->dev, &sm, NULL, &r->fs);
        if (vr != VK_SUCCESS && (pf || uf)) { sm.codeSize = d->fs_bytes; sm.pCode = d->fs; vr = vk->CreateShaderModule(vk->dev, &sm, NULL, &r->fs); }
        free(pf); free(uf);
        if (vr != VK_SUCCESS) goto fail;
    }
    r->n[0] = d->nvbind; r->n[1] = d->nfbind;
    if (!make_layout(vk, d->nvbind, d->vbinds, VK_SHADER_STAGE_VERTEX_BIT, r->kinds[0], r->binds[0], r->statics[0], count, &r->dsl[0])) goto fail;
    if (!make_layout(vk, d->nfbind, d->fbinds, VK_SHADER_STAGE_FRAGMENT_BIT, r->kinds[1], r->binds[1], r->statics[1], count, &r->dsl[1])) goto fail;
    {   // sets 2 (empty) and 3 (the input attachments of a framebuffer-fetch fragment shader, bindings as the translator numbers them)
        VkDescriptorSetLayoutBinding ib[RN_VK_MAX_BINDINGS];
        unsigned ni = 0;
        for (unsigned i = 0; i < d->nfbind; i++)
            if (d->fbinds[i].kind == RN_VK_INPUT_ATTACHMENT) ib[ni++] = (VkDescriptorSetLayoutBinding){.binding = d->fbinds[i].binding, .descriptorType = VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT, .descriptorCount = 1, .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT};
        r->n_in = ni;
        VkDescriptorSetLayoutCreateInfo e = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO}, in = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = ni, .pBindings = ni ? ib : NULL};
        if (vk->CreateDescriptorSetLayout(vk->dev, &e, NULL, &r->dsl_empty) != VK_SUCCESS) goto fail;
        if (vk->CreateDescriptorSetLayout(vk->dev, &in, NULL, &r->dsl_in) != VK_SUCCESS) goto fail;
    }
    VkDescriptorSetLayout all[4] = {r->dsl[0], r->dsl[1], r->dsl_empty, r->dsl_in};
    VkPipelineLayoutCreateInfo plci = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 4, .pSetLayouts = all};
    if (vk->CreatePipelineLayout(vk->dev, &plci, NULL, &r->pl) != VK_SUCCESS) goto fail;
    // The pass the pipeline is made for: every attachment is loaded and stored and stays in GENERAL (clears are done by the caller before the pass).
    VkAttachmentDescription att[9];
    VkAttachmentReference ref[8];
    VkPipelineColorBlendAttachmentState cba[8];
    for (unsigned i = 0; i < r->nt; i++) {
        r->fmts[i] = render_vkformat(d->target_formats[i]);
        if (r->fmts[i] == VK_FORMAT_UNDEFINED) goto fail;
        att[i] = (VkAttachmentDescription){.format = r->fmts[i], .samples = (VkSampleCountFlagBits)r->samples, .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD, .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
                                           .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE, .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
                                           .initialLayout = VK_IMAGE_LAYOUT_GENERAL, .finalLayout = VK_IMAGE_LAYOUT_GENERAL};
        ref[i] = (VkAttachmentReference){i, VK_IMAGE_LAYOUT_GENERAL};
        const rn_vk_blend *bl = &d->blend[i];
        r->blended |= bl->enabled != 0;
        cba[i] = (VkPipelineColorBlendAttachmentState){.blendEnable = bl->enabled ? VK_TRUE : VK_FALSE, .srcColorBlendFactor = bl->src_rgb, .dstColorBlendFactor = bl->dst_rgb, .colorBlendOp = bl->op_rgb,
                                                       .srcAlphaBlendFactor = bl->src_a, .dstAlphaBlendFactor = bl->dst_a, .alphaBlendOp = bl->op_a, .colorWriteMask = bl->write_mask};
    }
    // every colour attachment is also an input attachment (framebuffer fetch), with a self dependency so a draw sees what the earlier draws of the pass wrote at the same pixel.
    // Not in a multisample pass: the translator's input attachments are single-sample (subpassInput), so a framebuffer-fetch shader is refused there.
    if (r->samples > 1 && r->n_in) goto fail;
    VkSubpassDescription sub = {.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS, .inputAttachmentCount = r->samples > 1 ? 0 : r->nt, .pInputAttachments = ref, .colorAttachmentCount = r->nt, .pColorAttachments = ref};
    VkAttachmentReference dref = {r->nt, VK_IMAGE_LAYOUT_GENERAL};
    if (d->depth_format && vk->eds) {            // depth (and stencil) attachment after the colour ones, loaded and stored, in GENERAL like the others
        const VkFormat df = d->depth_format == RN_VK_D16 ? VK_FORMAT_D16_UNORM : d->depth_format == RN_VK_D32 ? VK_FORMAT_D32_SFLOAT : VK_FORMAT_D32_SFLOAT_S8_UINT;
        r->depth = 1; r->stencil = d->depth_format == RN_VK_D32S8;
        att[r->nt] = (VkAttachmentDescription){.format = df, .samples = (VkSampleCountFlagBits)r->samples, .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD, .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
                                               .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_LOAD, .stencilStoreOp = VK_ATTACHMENT_STORE_OP_STORE, .initialLayout = VK_IMAGE_LAYOUT_GENERAL, .finalLayout = VK_IMAGE_LAYOUT_GENERAL};
        sub.pDepthStencilAttachment = &dref;
    }
    // The second self dependency allows the colour barrier before a blended draw (see the draw loop). Every pass declares both, whatever its
    // pipeline blends, because render passes with different dependencies are not compatible and one pass mixes the draws of several pipelines.
    VkSubpassDependency selfdep[2] = {
        {.srcSubpass = 0, .dstSubpass = 0, .srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, .dstStageMask = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
         .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, .dstAccessMask = VK_ACCESS_INPUT_ATTACHMENT_READ_BIT, .dependencyFlags = VK_DEPENDENCY_BY_REGION_BIT},
        {.srcSubpass = 0, .dstSubpass = 0, .srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, .dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
         .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, .dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, .dependencyFlags = VK_DEPENDENCY_BY_REGION_BIT}};
    VkRenderPassCreateInfo rpi = {.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO, .attachmentCount = r->nt + (r->depth ? 1 : 0), .pAttachments = att, .subpassCount = 1, .pSubpasses = &sub, .dependencyCount = 2, .pDependencies = selfdep};
    if (vk->CreateRenderPass(vk->dev, &rpi, NULL, &r->rp) != VK_SUCCESS) goto fail;
    static const VkPrimitiveTopology topo[5] = {VK_PRIMITIVE_TOPOLOGY_POINT_LIST, VK_PRIMITIVE_TOPOLOGY_LINE_LIST, VK_PRIMITIVE_TOPOLOGY_LINE_STRIP, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST,
                                                VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP};
    VkPipelineShaderStageCreateInfo st[2] = {
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = r->vs, .pName = "main"},
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = r->fs, .pName = "main"}};
    VkVertexInputBindingDescription vb[16];
    VkVertexInputAttributeDescription va[16];
    if (d->nvlayout > 16 || d->nvattr > 16) goto fail;
    for (unsigned i = 0; i < d->nvlayout; i++) {
        if (d->vlayouts[i].binding >= 31) goto fail;
        vb[i] = (VkVertexInputBindingDescription){d->vlayouts[i].binding, d->vlayouts[i].stride, d->vlayouts[i].per_instance ? VK_VERTEX_INPUT_RATE_INSTANCE : VK_VERTEX_INPUT_RATE_VERTEX};
        r->vlbind[r->nvl++] = d->vlayouts[i].binding;
    }
    for (unsigned i = 0; i < d->nvattr; i++) va[i] = (VkVertexInputAttributeDescription){d->vattrs[i].location, d->vattrs[i].binding, (VkFormat)d->vattrs[i].format, d->vattrs[i].offset};
    VkPipelineVertexInputStateCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO, .vertexBindingDescriptionCount = d->nvlayout, .pVertexBindingDescriptions = vb,
                                               .vertexAttributeDescriptionCount = d->nvattr, .pVertexAttributeDescriptions = va};
    VkPipelineInputAssemblyStateCreateInfo ia = {.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, .topology = topo[d->topology < 5 ? d->topology : 3],
                                                         .primitiveRestartEnable = (d->topology == 2 || d->topology == 4) ? VK_TRUE : VK_FALSE};   // Metal restarts a strip at the maximum index (0xFFFF or 0xFFFFFFFF) of an indexed draw, always
    VkPipelineViewportDepthClipControlCreateInfoEXT dcc = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_DEPTH_CLIP_CONTROL_CREATE_INFO_EXT, .negativeOneToOne = VK_TRUE};
    if (d->opengl_clip && !vk->dcc) { static int saidDcc; if (rn_log && !saidDcc++) rn_log("rn_vk: opengl_clip requested but VK_EXT_depth_clip_control is unavailable"); }
    VkPipelineViewportStateCreateInfo vp = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .pNext = (d->opengl_clip && vk->dcc) ? &dcc : NULL, .viewportCount = 1, .scissorCount = 1};
    VkPipelineRasterizationStateCreateInfo rs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO, .polygonMode = VK_POLYGON_MODE_FILL, .cullMode = d->cull_mode,
                                                 .frontFace = d->front_clockwise ? VK_FRONT_FACE_CLOCKWISE : VK_FRONT_FACE_COUNTER_CLOCKWISE, .lineWidth = 1.0f};
    VkPipelineMultisampleStateCreateInfo ms = {.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO, .rasterizationSamples = (VkSampleCountFlagBits)r->samples};
    VkPipelineColorBlendStateCreateInfo cb = {.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, .attachmentCount = r->nt, .pAttachments = cba};
    VkDynamicState dyn[12] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_BLEND_CONSTANTS};
    unsigned ndyn = 3;
    VkPipelineDepthStencilStateCreateInfo dss = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO, .depthCompareOp = VK_COMPARE_OP_ALWAYS,
                                                 .front = {.compareOp = VK_COMPARE_OP_ALWAYS}, .back = {.compareOp = VK_COMPARE_OP_ALWAYS}};
    if (r->depth) {                              // all of it is set per draw (rn_vk_ds)
        dyn[ndyn++] = VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE_EXT; dyn[ndyn++] = VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE_EXT; dyn[ndyn++] = VK_DYNAMIC_STATE_DEPTH_COMPARE_OP_EXT;
        dyn[ndyn++] = VK_DYNAMIC_STATE_STENCIL_TEST_ENABLE_EXT; dyn[ndyn++] = VK_DYNAMIC_STATE_STENCIL_OP_EXT;
        dyn[ndyn++] = VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK; dyn[ndyn++] = VK_DYNAMIC_STATE_STENCIL_WRITE_MASK; dyn[ndyn++] = VK_DYNAMIC_STATE_STENCIL_REFERENCE;
    }
    VkPipelineDynamicStateCreateInfo ds = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, .dynamicStateCount = ndyn, .pDynamicStates = dyn};
    VkGraphicsPipelineCreateInfo gp = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .stageCount = d->fs ? 2 : 1, .pStages = st, .pVertexInputState = &vi, .pInputAssemblyState = &ia,
                                       .pViewportState = &vp, .pRasterizationState = &rs, .pMultisampleState = &ms, .pDepthStencilState = r->depth ? &dss : NULL, .pColorBlendState = &cb, .pDynamicState = &ds, .layout = r->pl,
                                       .renderPass = r->rp, .subpass = 0};
    if (vk->CreateGraphicsPipelines(vk->dev, vk->pcache, 1, &gp, NULL, &r->pipe) != VK_SUCCESS) goto fail;
    pipecache_note(vk);
    return r;
fail:
    rn_vk_render_destroy(vk, r);
    return NULL;
}

void rn_vk_render_destroy(rn_vk *vk, rn_vk_render *r) {
    if (!r) return;
    if (r->pipe) vk->DestroyPipeline(vk->dev, r->pipe, NULL);
    if (r->rp) vk->DestroyRenderPass(vk->dev, r->rp, NULL);
    if (r->pl) vk->DestroyPipelineLayout(vk->dev, r->pl, NULL);
    for (int s = 0; s < 2; s++) {
        for (unsigned i = 0; i < r->n[s]; i++) if (r->statics[s][i]) vk->DestroySampler(vk->dev, r->statics[s][i], NULL);
        if (r->dsl[s]) vk->DestroyDescriptorSetLayout(vk->dev, r->dsl[s], NULL);
    }
    if (r->dsl_empty) vk->DestroyDescriptorSetLayout(vk->dev, r->dsl_empty, NULL);
    if (r->dsl_in) vk->DestroyDescriptorSetLayout(vk->dev, r->dsl_in, NULL);
    if (r->vs) vk->DestroyShaderModule(vk->dev, r->vs, NULL);
    if (r->fs) vk->DestroyShaderModule(vk->dev, r->fs, NULL);
    free(r);
}

// vkCmdClearColorImage works in the format of the image, not of the view the pass uses: for a view whose red-blue order differs from the image's (BGRA8 over RGBA8) the two colour
// components are swapped here so that the clear colour means what the view says. (sRGB views over UNORM images, or the reverse, are not corrected.)
static void clear_value(const rn_vk_image *im, const float c[4], VkClearColorValue *out) {
    memcpy(out->float32, c, sizeof(out->float32));
    if (!im->base) return;
    const int vb = im->fmt == VK_FORMAT_B8G8R8A8_UNORM || im->fmt == VK_FORMAT_B8G8R8A8_SRGB, rb = im->base->fmt == VK_FORMAT_B8G8R8A8_UNORM || im->base->fmt == VK_FORMAT_B8G8R8A8_SRGB;
    if (vb != rb) { out->float32[0] = c[2]; out->float32[2] = c[0]; }
}

// ------------------------------------------------------------------------------------------------------------------------------------ depth images
// The depth (and stencil) attachment of a pass lives on the card only: no host copy, never read back. It stays in GENERAL; the first use takes it out of UNDEFINED and clears it.
struct rn_vk_depth { VkImage img; VkImageView view; VkDeviceMemory mem; VkFormat fmt; uint32_t w, h; int stencil, init; uint32_t samples; };
int rn_vk_depth_format_has_stencil(int format) { return format == RN_VK_D32S8; }
rn_vk_depth *rn_vk_depth_create(rn_vk *vk, int format, uint32_t w, uint32_t h) { return rn_vk_depth_create_ms(vk, format, w, h, 1); }
rn_vk_depth *rn_vk_depth_create_ms(rn_vk *vk, int format, uint32_t w, uint32_t h, uint32_t samples) {
    if (samples < 1) samples = 1;
    if (!vk || !vk->eds || !w || !h || (format != RN_VK_D16 && format != RN_VK_D32 && format != RN_VK_D32S8) || (samples > 1 && !(vk->sampleCounts & samples))) return NULL;
    rn_vk_depth *d = calloc(1, sizeof(*d));
    if (!d) return NULL;
    d->samples = samples;
    d->fmt = format == RN_VK_D16 ? VK_FORMAT_D16_UNORM : format == RN_VK_D32 ? VK_FORMAT_D32_SFLOAT : VK_FORMAT_D32_SFLOAT_S8_UINT;
    d->w = w; d->h = h; d->stencil = format == RN_VK_D32S8;
    VkFormatProperties fp;
    vk->GetPhysicalDeviceFormatProperties(vk->pd, d->fmt, &fp);
    if (!(fp.optimalTilingFeatures & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT)) goto fail;
    VkImageCreateInfo ici = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = d->fmt, .extent = {w, h, 1}, .mipLevels = 1, .arrayLayers = 1,
                             .samples = (VkSampleCountFlagBits)samples, .tiling = VK_IMAGE_TILING_OPTIMAL, .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED, .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
                             .usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT};
    if (vk->CreateImage(vk->dev, &ici, NULL, &d->img) != VK_SUCCESS) goto fail;
    VkMemoryRequirements mr;
    vk->GetImageMemoryRequirements(vk->dev, d->img, &mr);
    int mt = -1;
    for (uint32_t i = 0; i < vk->mp.memoryTypeCount; i++)
        if ((mr.memoryTypeBits & (1u << i)) && (vk->mp.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) { mt = (int)i; break; }
    if (mt < 0) goto fail;
    VkMemoryAllocateInfo mai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = mr.size, .memoryTypeIndex = (uint32_t)mt};
    if (vk->AllocateMemory(vk->dev, &mai, NULL, &d->mem) != VK_SUCCESS || vk->BindImageMemory(vk->dev, d->img, d->mem, 0) != VK_SUCCESS) goto fail;
    VkImageViewCreateInfo vci = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = d->img, .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = d->fmt,
                                 .subresourceRange = {VK_IMAGE_ASPECT_DEPTH_BIT | (d->stencil ? VK_IMAGE_ASPECT_STENCIL_BIT : 0), 0, 1, 0, 1}};
    if (vk->CreateImageView(vk->dev, &vci, NULL, &d->view) != VK_SUCCESS) goto fail;
    return d;
fail:
    rn_vk_depth_destroy(vk, d);
    return NULL;
}
void rn_vk_depth_destroy(rn_vk *vk, rn_vk_depth *d) {
    if (!d) return;
    bsync(vk);                                   // a recorded pass may still use it
    if (d->view) vk->DestroyImageView(vk->dev, d->view, NULL);
    if (d->img) vk->DestroyImage(vk->dev, d->img, NULL);
    if (d->mem) vk->FreeMemory(vk->dev, d->mem, NULL);
    free(d);
}
// Commands that take the depth image out of UNDEFINED on its first use and clear what the pass asked to clear (everything on the first use); the stencil aspect only when it exists.
static void depth_prepare(rn_vk *vk, VkCommandBuffer cb, const rn_vk_depth_target *dt) {
    rn_vk_depth *d = dt->depth;
    const VkImageAspectFlags all = VK_IMAGE_ASPECT_DEPTH_BIT | (d->stencil ? VK_IMAGE_ASPECT_STENCIL_BIT : 0);
    const int first = !d->init;
    const int cd = dt->clear_depth || first, cs = d->stencil && (dt->clear_stencil || first);
    VkImageMemoryBarrier ib = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT, .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
                               .oldLayout = first ? VK_IMAGE_LAYOUT_UNDEFINED : VK_IMAGE_LAYOUT_GENERAL, .newLayout = VK_IMAGE_LAYOUT_GENERAL, .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                               .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .image = d->img, .subresourceRange = {all, 0, 1, 0, 1}};
    vk->CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &ib);
    if (cd || cs) {
        VkClearDepthStencilValue cv = {.depth = first && !dt->clear_depth ? 0.0f : dt->depth_value, .stencil = first && !dt->clear_stencil ? 0 : dt->stencil_value};
        VkImageSubresourceRange rg = {(cd ? VK_IMAGE_ASPECT_DEPTH_BIT : 0) | (cs ? VK_IMAGE_ASPECT_STENCIL_BIT : 0), 0, 1, 0, 1};
        vk->CmdClearDepthStencilImage(cb, d->img, VK_IMAGE_LAYOUT_GENERAL, &cv, 1, &rg);
    }
    d->init = 1;
}

// Metal's multisample resolve store action: each multisample target with a resolve image is resolved into it once the pass is done (vkCmdResolveImage, outside the render pass: a
// resolve attachment would make the pass incompatible with pipelines made without one). The caller has made the pass's writes visible to the transfer stage; the resolve's writes are made
// visible to everything that follows. Returns how many were resolved.
static unsigned record_resolves(rn_vk *vk, VkCommandBuffer cb, const rn_vk_target *targets, unsigned nt) {
    unsigned n = 0;
    for (unsigned i = 0; i < nt; i++) {
        const rn_vk_image *s = targets[i].image, *d = targets[i].resolve;
        if (!d || !RN_IMG_MS(s)) continue;
        const VkImageResolve r = {.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, d->blevel, 0, 1}, .extent = {s->w, s->h, 1}};
        vk->CmdResolveImage(cb, s->img, VK_IMAGE_LAYOUT_GENERAL, d->img, VK_IMAGE_LAYOUT_GENERAL, 1, &r);
        n++;
    }
    if (n) {
        VkMemoryBarrier mb = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
                              .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_HOST_READ_BIT};
        vk->CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &mb, 0, NULL, 0, NULL);
    }
    return n;
}

// A pass without draws: only its clears. They are done outside a render pass (vkCmdClearColorImage) and the images' host copies are brought up to date.
static void record_clear(rn_vk *vk, VkCommandBuffer cb, const rn_vk_target *targets, unsigned nt, const rn_vk_depth_target *dt) {
    rn_vk_image *im[16]; unsigned nim = 0;
    for (unsigned i = 0; i < nt; i++) { im[nim++] = targets[i].image; if (targets[i].resolve) im[nim++] = targets[i].resolve; }
    images_in(vk, cb, im, nim);
    VkMemoryBarrier tt = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_HOST_WRITE_BIT, .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT};
    vk->CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_HOST_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &tt, 0, NULL, 0, NULL);
    unsigned cleared = 0;
    rn_vk_image *out[16];
    for (unsigned i = 0; i < nt; i++) {
        if (targets[i].resolve) out[cleared++] = targets[i].resolve;
        if (!targets[i].clear) continue;
        VkClearColorValue cc;
        clear_value(targets[i].image, targets[i].color, &cc);
        VkImageSubresourceRange rg = {VK_IMAGE_ASPECT_COLOR_BIT, targets[i].image->blevel, 1, 0, VK_REMAINING_ARRAY_LAYERS};   // a view of a lower level clears that level
        vk->CmdClearColorImage(cb, targets[i].image->img, VK_IMAGE_LAYOUT_GENERAL, &cc, 1, &rg);
        if (!targets[i].discard) out[cleared++] = targets[i].image;
    }
    VkMemoryBarrier fromClear = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT};
    vk->CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &fromClear, 0, NULL, 0, NULL);
    if (dt && dt->depth && (dt->clear_depth || dt->clear_stencil || !dt->depth->init)) depth_prepare(vk, cb, dt);
    record_resolves(vk, cb, targets, nt);
    images_mark_gpu(out, cleared);
}
static int clear_targets(rn_vk *vk, const rn_vk_target *targets, unsigned nt, const rn_vk_depth_target *dt) {
    {   // Inside an open batch the clear is recorded there, in order with the passes before and after it: a submit of its own with a wait cost 2 ms each and ended the batch before it.
        int valid = 1;
        for (unsigned i = 0; i < nt && valid; i++) valid = targets[i].image && targets[i].image->color && (!targets[i].resolve || (RN_IMG_MS(targets[i].image) && !RN_IMG_MS(targets[i].resolve) && targets[i].resolve->fmt == targets[i].image->fmt));
        if (valid) {
            batch_lock();
            VkCommandBuffer bcb = batch_cb(vk);
            if (bcb) {
                record_clear(vk, bcb, targets, nt, dt);
                for (unsigned i = 0; i < nt; i++) { batch_hold(vk, targets[i].image); if (targets[i].resolve) batch_hold(vk, targets[i].resolve); }
                batch_unlock();
                return 0;
            }
            batch_unlock();
        }
    }
    bsync(vk);
    rn_vk_image *im[16];
    unsigned nim = 0;
    for (unsigned i = 0; i < nt; i++) {
        if (!targets[i].image || !targets[i].image->color) return 6;
        im[nim++] = targets[i].image;
        if (targets[i].resolve) { if (!RN_IMG_MS(targets[i].image) || RN_IMG_MS(targets[i].resolve) || targets[i].resolve->fmt != targets[i].image->fmt) return 6; im[nim++] = targets[i].resolve; }
    }
    int rc = 2;
    VkFence fence = VK_NULL_HANDLE;
    VkCommandBuffer cb = VK_NULL_HANDLE;
    VkCommandBufferAllocateInfo cba = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = vk->pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
    if (vk->AllocateCommandBuffers(vk->dev, &cba, &cb) != VK_SUCCESS) return 2;
    VkCommandBufferBeginInfo cbb = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    if (vk->BeginCommandBuffer(cb, &cbb) != VK_SUCCESS) goto done;
    record_clear(vk, cb, targets, nt, dt);
    if (vk->EndCommandBuffer(cb) != VK_SUCCESS) goto done;
    VkFenceCreateInfo fci = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    if (vk->CreateFence(vk->dev, &fci, NULL, &fence) != VK_SUCCESS) goto done;
    VkSubmitInfo si = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cb};
    if (rn_qsubmit(vk, vk->queue, 1, &si, fence) != VK_SUCCESS) goto done;
    rc = vk->WaitForFences(vk->dev, 1, &fence, VK_TRUE, 8000000000ull) == VK_SUCCESS ? 0 : 3;
done:
    if (fence) vk->DestroyFence(vk->dev, fence, NULL);
    if (cb) vk->FreeCommandBuffers(vk->dev, vk->pool, 1, &cb);
    return rc;
}

// Does a draw sample one of the pass's own render targets (QuartzCore reads the destination as a texture when the device has no framebuffer fetch, and relies on Metal's texture
// barrier between draws)? Such a draw needs the earlier draws' writes made visible first, and the next draw must not overtake its reads.
static int samples_target(const rn_vk_draw *dr, const rn_vk_target *targets, unsigned nt) {
    for (int s = 0; s < 2; s++) {
        const rn_vk_arg *args = s ? dr->fargs : dr->vargs;
        if (!args) continue;
        for (unsigned i = 0; i < dr->pipe->n[s]; i++) {
            if (dr->pipe->kinds[s][i] != RN_VK_SAMPLED_IMAGE || !args[i].image) continue;
            for (unsigned t = 0; t < nt; t++) if (same_backing_image(args[i].image, targets[t].image)) return 1;
        }
    }
    return 0;
}

// YES when a draw samples the image (or a view / hostmem alias of it). When snapshotOnly is set,
// only a view compatible with the 2D single-level snapshot image matches.
static int draw_samples_image(const rn_vk_draw *dr, const rn_vk_image *target, int snapshotOnly) {
    for (int s = 0; s < 2; s++) {
        const rn_vk_arg *args = s ? dr->fargs : dr->vargs;
        if (!args) continue;
        for (unsigned i = 0; i < dr->pipe->n[s]; i++) {
            if (dr->pipe->kinds[s][i] != RN_VK_SAMPLED_IMAGE || !args[i].image) continue;
            const rn_vk_image *im = args[i].image;
            if (snapshotOnly ? snapshot_view_matches(im, target) : same_backing_image(im, target)) return 1;
        }
    }
    return 0;
}
// A pass that clears a target and samples that same target from its first draw (macOS 26 QuartzCore: the downsample of a backdrop is drawn into a corner of the texture that holds
// the backdrop, in a pass that clears it). On Apple's tile GPUs the clear happens in tile memory, so the draw reads the texture as it was before the pass; here the clear is a
// vkCmdClearColorImage before the pass and the draw read black (the Dock's and the sidebars' glass were black). Such a target is drawn into a scratch image of the same format and size
// (cleared instead of it), the draws sample the target untouched, and the scratch is copied into the target after the pass. Returns the scratch, or NULL to keep the plain path
// (a view, an array, a multisample target, a full cache whose images the batch still uses). The scratch images are kept per format and size and reused.
static rn_vk_image *scratch_for_color_target(rn_vk *vk, const rn_vk_image *im, rn_vk_image *const *taken, unsigned ntaken) {
    if (!im || !im->rnfmt) return NULL;
    for (unsigned i = 0; i < RN_CLR_SCRATCH_MAX; i++) {
        rn_vk_image *s = vk->clrScratch[i];
        int busy = 0;                                                    // two targets of one pass with the same format and size need two scratch images
        for (unsigned k = 0; k < ntaken; k++) busy |= taken[k] == s;
        if (s && !busy && s->rnfmt == im->rnfmt && s->w == im->w && s->h == im->h) return s;
    }
    unsigned slot = RN_CLR_SCRATCH_MAX;
    for (unsigned step = 0; step < RN_CLR_SCRATCH_MAX; step++) {
        const unsigned cand = (vk->clrScratchNext + step) % RN_CLR_SCRATCH_MAX;
        int busy = 0;
        for (unsigned k = 0; k < ntaken; k++) busy |= taken[k] && taken[k] == vk->clrScratch[cand];
        if (busy) continue;
        if (!vk->clrScratch[cand] || !vk->clrScratch[cand]->pending) { slot = cand; break; }
    }
    if (slot == RN_CLR_SCRATCH_MAX) return NULL;
    if (vk->clrScratch[slot]) {
        rn_vk_image_destroy(vk, vk->clrScratch[slot]);
        vk->clrScratch[slot] = NULL;
    }
    rn_vk_image *s = rn_vk_image_create(vk, im->rnfmt, im->w, im->h);
    if (!s || !s->color || s->fmt != im->fmt) { if (s) rn_vk_image_destroy(vk, s); return NULL; }
    vk->clrScratch[slot] = s;
    vk->clrScratchNext = (slot + 1) % RN_CLR_SCRATCH_MAX;
    return s;
}

static rn_vk_image *scratch_for_cleared_target(rn_vk *vk, const rn_vk_target *t, const rn_vk_draw *draws, unsigned nd, rn_vk_image *const *taken, unsigned ntaken) {
    rn_vk_image *im = t->image;
    if (!t->clear || t->resolve || im->base || RN_IMG_MS(im) || im->d != 1 || im->array || im->blevel || !nd ||
        (!im->initialized && !im->dirty && !im->hostmem) || !draw_samples_image(&draws[0], im, 0)) return NULL;
    rn_vk_image *s = scratch_for_color_target(vk, im, taken, ntaken);
    static int said; if (s && rn_log && said++ < 8) rn_log("rn_vk: a cleared %ux%u target is sampled by its own first draw: drawn into a scratch image, copied after the pass", im->w, im->h);
    return s;
}

// Copy the live color attachment into a separate feedback snapshot image so draws
// never sample stale pre-clear pixels or read/write the same attachment image.
static void snapshot_color_feedback(rn_vk *vk, VkCommandBuffer cb, rn_vk_image *src, rn_vk_image *dst) {
    VkMemoryBarrier toCopy = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                              .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
                              .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT};
    vk->CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                           0, 1, &toCopy, 0, NULL, 0, NULL);
    const VkImageCopy copy = {.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                              .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                              .extent = {src->w, src->h, 1}};
    vk->CmdCopyImage(cb, src->img, VK_IMAGE_LAYOUT_GENERAL, dst->img, VK_IMAGE_LAYOUT_GENERAL, 1, &copy);
    VkMemoryBarrier toDraw = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                              .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
                              .dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                                               VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT};
    vk->CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT,
                           0, 1, &toDraw, 0, NULL, 0, NULL);
}

static void snap_record(rn_vk *vk, VkCommandBuffer cb, rn_vk_image *img, unsigned draw) {
    if (vk->nsnap >= 32) return;
    rn_vk_buffer *b = rn_vk_buffer_create(vk, (size_t)img->w * img->h * 4);
    if (!b) return;
    VkMemoryBarrier toT = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_SHADER_WRITE_BIT, .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT};
    vk->CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &toT, 0, NULL, 0, NULL);
    VkBufferImageCopy bc = {.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = {img->w, img->h, 1}};
    vk->CmdCopyImageToBuffer(cb, img->img, VK_IMAGE_LAYOUT_GENERAL, b->buf, 1, &bc);
    VkMemoryBarrier hb = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .dstAccessMask = VK_ACCESS_HOST_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT};
    vk->CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 1, &hb, 0, NULL, 0, NULL);
    vk->snap[vk->nsnap].b = b; vk->snap[vk->nsnap].seq = rn_vk_snap_seq; vk->snap[vk->nsnap].draw = draw; vk->snap[vk->nsnap].w = img->w; vk->snap[vk->nsnap].h = img->h; vk->nsnap++;
}
int rn_vk_render_pass(rn_vk *vk, const rn_vk_target *targets, unsigned nt, const rn_vk_draw *draws, unsigned nd) { return rn_vk_render_pass_ds(vk, targets, nt, NULL, draws, nd); }
int rn_vk_render_pass_ds(rn_vk *vk, const rn_vk_target *targets, unsigned nt, const rn_vk_depth_target *dt, const rn_vk_draw *draws, unsigned nd) {
    if (!nt || nt > 8) return 6;
    g_readback_vk = vk;
    if (dt && (!dt->depth || !vk->eds)) dt = NULL;                       // no depth image, or a card that cannot test depth here: the pass runs without it (its pipelines have none either)
    if (!nd) return clear_targets(vk, targets, nt, dt);
    rn_vk_render *p0 = draws[0].pipe;
    for (unsigned i = 0; i < nt; i++) {
        if (!targets[i].image || !targets[i].image->color || targets[i].image->w != targets[0].image->w || targets[i].image->h != targets[0].image->h) return 6;
        if (rn_vk_image_samples(targets[i].image) != rn_vk_image_samples(targets[0].image)) return 6;
        const rn_vk_image *rv = targets[i].resolve;   // a resolve target: a plain image of the same size and format as the multisample target
        if (rv && (!RN_IMG_MS(targets[i].image) || RN_IMG_MS(rv) || rv->w != targets[i].image->w || rv->h != targets[i].image->h || rv->fmt != targets[i].image->fmt)) return 6;
    }
    const uint32_t ns = rn_vk_image_samples(targets[0].image);
    if (dt && (dt->depth->samples > 1 ? dt->depth->samples : 1) != ns) return 6;
    for (unsigned d = 0; d < nd; d++) {
        const rn_vk_render *p = draws[d].pipe;
        if (!p || p->nt != nt || p->samples != ns || p->depth != (dt != NULL) || (dt && p->stencil != dt->depth->stencil)) {
            static int said; if (rn_log && said++ < 12) rn_log("rn_vk: pass/pipeline mismatch: draw %u of %u, pipeline %p: targets %u (pass %u), samples %u (pass %u), depth %d (pass %d), stencil %d", d, nd, (const void *)p, p ? p->nt : 0, nt, p ? p->samples : 0, ns, p ? (int)p->depth : -1, dt != NULL, p ? (int)p->stencil : -1);
            return 5;
        }
        for (unsigned i = 0; i < nt; i++) if (p->fmts[i] != targets[i].image->fmt) {
            static int said2; if (rn_log && said2++ < 12) rn_log("rn_vk: pass/pipeline mismatch: target %u format %u, pipeline wants %u", i, (unsigned)targets[i].image->fmt, (unsigned)p->fmts[i]);
            return 5;
        }
    }
    const uint32_t W = targets[0].image->w, H = targets[0].image->h;
    // The render area (renderTargetWidth/Height): QuartzCore draws each level of a blur chain into the top left corner of one texture, in a pass that clears. Metal clears only the
    // area, so the levels made before survive; a clear of the whole image lost them and the Dock's and the sidebars' glass sampled black. With a smaller area the clear is done inside
    // the render pass (vkCmdClearAttachments over the area) instead of vkCmdClearColorImage, the render area is the area and a scratch is copied back over the area only.
    const uint32_t AW = targets[0].area_w && targets[0].area_w < W ? targets[0].area_w : W, AH = targets[0].area_h && targets[0].area_h < H ? targets[0].area_h : H;
    const int partial = AW < W || AH < H;
    int rc = 2;
    VkDescriptorPool pool = VK_NULL_HANDLE;
    VkFramebuffer fb = VK_NULL_HANDLE;
    VkCommandBuffer cb = VK_NULL_HANDLE;
    pthread_once(&g_bmu_once, bmu_init);
    pthread_mutex_lock(&g_bmu);                  // recursive: held for the whole batch by its thread
    VkDescriptorSet *sets = calloc(3 * (size_t)nd, sizeof(*sets));      // per draw: vertex, fragment, input attachments
    size_t nbt = 1;                              // the bindings of all draws (one more, so that no table is empty)
    for (unsigned d = 0; d < nd; d++) nbt += draws[d].pipe->n[0] + draws[d].pipe->n[1];
    rn_vk_image **in = calloc(16 + nbt, sizeof(*in));
    rn_vk_image **out = calloc(16 + nbt, sizeof(*out));
    VkWriteDescriptorSet *w = calloc(nbt, sizeof(*w));
    VkDescriptorBufferInfo *bi = calloc(nbt, sizeof(*bi));
    VkDescriptorImageInfo *ii = calloc(nbt, sizeof(*ii));
    if (!sets || !in || !out || !w || !bi || !ii) goto done;
    unsigned nin = 0, nout = 0, nw = 0;
    for (unsigned i = 0; i < nt; i++) { in[nin++] = targets[i].image; if (!targets[i].discard) out[nout++] = targets[i].image; }
    for (unsigned i = 0; i < nt; i++) if (targets[i].resolve) { in[nin++] = targets[i].resolve; out[nout++] = targets[i].resolve; }
    rn_vk_image *scr[8] = {NULL};                // fallback scratch attachment per target when colorFeedback cannot be used
    rn_color_feedback colorFeedback = {NULL, NULL};
    int anyFetch = 0, anyTargetSampled = 0, anyTargetSampledAll = 0;
    for (unsigned d = 0; d < nd; d++) {
        if (draws[d].pipe->n_in) anyFetch = 1;
        if (nt == 1) {
            if (draw_samples_image(&draws[d], targets[0].image, 0)) anyTargetSampledAll = 1;
            if (draw_samples_image(&draws[d], targets[0].image, 1)) anyTargetSampled = 1;
        }
    }
    if (nt == 1 && anyTargetSampled && !anyFetch && !targets[0].resolve &&
        !targets[0].image->base && !RN_IMG_MS(targets[0].image) &&
        targets[0].image->d == 1 && !targets[0].image->array && !targets[0].image->blevel &&
        !targets[0].image->swizzled && targets[0].image->levels <= 1) {
        rn_vk_image *snap = scratch_for_color_target(vk, targets[0].image, &targets[0].image, 1);
        if (snap) {
            colorFeedback.target = targets[0].image;
            colorFeedback.snapshot = snap;
            in[nin++] = snap;
            static int fbOn;
            if (rn_log && fbOn++ < 6)
                rn_log("rn_vk: color feedback snapshot active for %ux%u rnfmt %d hostmem %d clear %d draws %u",
                       targets[0].image->w, targets[0].image->h, targets[0].image->rnfmt,
                       targets[0].image->hostmem, targets[0].clear != 0, nd);
        }
    }
    if (anyTargetSampledAll && !colorFeedback.snapshot) {
        static int fbSkip;
        if (rn_log && fbSkip++ < 6)
            rn_log("rn_vk: color feedback snapshot skipped for %ux%u rnfmt %d hostmem %d base %d lv %u/%u swz %d arr %d d %u fetch %d match %d",
                   targets[0].image->w, targets[0].image->h, targets[0].image->rnfmt,
                   targets[0].image->hostmem, targets[0].image->base != NULL,
                   targets[0].image->blevel, targets[0].image->levels,
                   targets[0].image->swizzled, targets[0].image->array,
                   targets[0].image->d, anyFetch, anyTargetSampled);
    }
    if (!colorFeedback.snapshot) {
        for (unsigned i = 0; i < nt; i++) if ((scr[i] = scratch_for_cleared_target(vk, &targets[i], draws, nd, scr, nt))) in[nin++] = scr[i];
    }
    // descriptor pool for every set of every draw (a set is written when the commands are recorded, so draws must not share one)
    uint32_t cnt[5] = {0, 0, 0, 0, 0};
    for (unsigned d = 0; d < nd; d++)
        for (int s = 0; s < 2; s++)
            for (unsigned i = 0; i < draws[d].pipe->n[s]; i++) {
                const unsigned k = draws[d].pipe->kinds[s][i];
                cnt[k == RN_VK_BUFFER ? 0 : k == RN_VK_SAMPLED_IMAGE ? 1 : k == RN_VK_STORAGE_IMAGE ? 2 : k == RN_VK_INPUT_ATTACHMENT ? 4 : 3]++;
            }
    VkDescriptorPoolSize ps[5];
    static const VkDescriptorType ty[5] = {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, VK_DESCRIPTOR_TYPE_SAMPLER, VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT};
    uint32_t nps = 0;
    for (int k = 0; k < 5; k++) if (cnt[k]) ps[nps++] = (VkDescriptorPoolSize){ty[k], cnt[k]};
    {   // One pool for all passes in a batch: sized for full compositor frames (4096+ sets) and grown if a batch
        // ever overflows mid-frame so WindowServer does not stall on mid-frame batch_flush/rn_wait_fences every ~60 draws.
        int overflowSets = 0, overflowCnt[5] = {0, 0, 0, 0, 0};
        if (vk->brec) {
            int room = vk->rpool && vk->rpoolUsedSets + 3 * nd <= vk->rpoolSets;
            if (vk->rpool && vk->rpoolUsedSets + 3 * nd > vk->rpoolSets) overflowSets = 1;
            for (int k = 0; k < 5; k++) if (vk->rpool && vk->rpoolUsed[k] + cnt[k] > vk->rpoolCnt[k]) { room = 0; overflowCnt[k] = 1; }
            if (!room) { const int fr = batch_flush(vk); if (fr) { rc = fr; goto done; } }
        }
        int grow = (overflowSets && vk->rpoolSets < 32768);
        for (int k = 0; k < 5; k++) if (overflowCnt[k] && vk->rpoolCnt[k] < 32768) grow = 1;
        int fits = !grow && vk->rpool && vk->rpoolSets >= 4096 && 3 * nd <= vk->rpoolSets;
        for (int k = 0; k < 5 && fits; k++) {
            const uint32_t minCnt = (k == 0 || k == 1) ? 8192u : 4096u;
            if (cnt[k] > vk->rpoolCnt[k] || vk->rpoolCnt[k] < minCnt) fits = 0;
        }
        if (fits) {
            if (!vk->brec) vk->ResetDescriptorPool(vk->dev, vk->rpool, 0);
        } else {
            if (vk->brec) { const int fr = batch_flush(vk); if (fr) { rc = fr; goto done; } }
            if (vk->rpool) vk->DestroyDescriptorPool(vk->dev, vk->rpool, NULL);
            vk->rpool = VK_NULL_HANDLE;
            uint32_t bigSets = 3 * nd * 2 > 4096u ? 3 * nd * 2 : 4096u;
            if (vk->rpoolSets > bigSets) bigSets = vk->rpoolSets;
            if (overflowSets && bigSets < 32768u) { bigSets *= 2u; if (bigSets > 32768u) bigSets = 32768u; }
            VkDescriptorPoolSize bigps[5];
            uint32_t bigCnt[5], nb = 0;
            for (int k = 0; k < 5; k++) {
                const uint32_t minCnt = (k == 0 || k == 1) ? 8192u : 4096u;
                uint32_t want = cnt[k] * 2 > minCnt ? cnt[k] * 2 : minCnt;
                if (vk->rpoolCnt[k] > want) want = vk->rpoolCnt[k];
                if (overflowCnt[k] && want < 32768u) { want *= 2u; if (want > 32768u) want = 32768u; }
                bigCnt[k] = want;
                bigps[nb++] = (VkDescriptorPoolSize){ty[k], bigCnt[k]};
            }
            VkDescriptorPoolCreateInfo dpi = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = bigSets, .poolSizeCount = nb, .pPoolSizes = bigps};
            if (vk->CreateDescriptorPool(vk->dev, &dpi, NULL, &vk->rpool) != VK_SUCCESS) { vk->rpool = VK_NULL_HANDLE; goto done; }
            vk->rpoolSets = bigSets;
            for (int k = 0; k < 5; k++) vk->rpoolCnt[k] = bigCnt[k];
        }
        pool = vk->rpool;
        vk->rpoolUsedSets += 3 * nd;
        for (int k = 0; k < 5; k++) vk->rpoolUsed[k] += cnt[k];
    }
    for (unsigned d = 0; d < nd; d++) {
        const rn_vk_render *p = draws[d].pipe;
        if (p->n_in) {
            VkDescriptorSetAllocateInfo dsa = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool = pool, .descriptorSetCount = 1, .pSetLayouts = &p->dsl_in};
            if (vk->AllocateDescriptorSets(vk->dev, &dsa, &sets[3 * d + 2]) != VK_SUCCESS) goto done;
        }
        for (int s = 0; s < 2; s++) {
            const rn_vk_arg *args = s ? draws[d].fargs : draws[d].vargs;
            if (p->n[s] && !args) { rc = 6; goto done; }
            if (d && draws[d - 1].pipe == p && !p->n_in && (!p->n[s] || !memcmp(args, s ? draws[d - 1].fargs : draws[d - 1].vargs, p->n[s] * sizeof(*args)))) {   // the stage reads what it read in the draw before: the same set
                sets[3 * d + s] = sets[3 * (d - 1) + s];
                continue;
            }
            VkDescriptorSetAllocateInfo dsa = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool = pool, .descriptorSetCount = 1, .pSetLayouts = &p->dsl[s]};
            if (vk->AllocateDescriptorSets(vk->dev, &dsa, &sets[3 * d + s]) != VK_SUCCESS) goto done;
            if (!p->n[s]) continue;
            const int fr = fill_writes(vk, p->n[s], p->kinds[s], p->binds[s], p->statics[s], args, sets[3 * d + s], sets[3 * d + 2], bi + nw, ii + nw, w + nw, in, &nin, out, &nout, NULL, &colorFeedback);
            if (fr) { rc = fr; goto done; }
            nw += p->n[s];
        }
    }
    if (nw) vk->UpdateDescriptorSets(vk->dev, nw, w, 0, NULL);
    VkImageView views[9];
    for (unsigned i = 0; i < nt; i++) views[i] = scr[i] ? scr[i]->view0 : targets[i].image->view0;
    if (dt) views[nt] = dt->depth->view;
    if (dt && (dt->depth->w < W || dt->depth->h < H)) goto done;                // the depth image must cover the colour targets
    VkFramebufferCreateInfo fbi = {.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO, .renderPass = p0->rp, .attachmentCount = nt + (dt ? 1 : 0), .pAttachments = views, .width = W, .height = H, .layers = 1};
    if (vk->CreateFramebuffer(vk->dev, &fbi, NULL, &fb) != VK_SUCCESS) goto done;
    if (vk->nbfb == vk->capbfb) { vk->capbfb = vk->capbfb ? vk->capbfb * 2 : 32; vk->bfb = realloc(vk->bfb, vk->capbfb * sizeof(*vk->bfb)); }
    vk->bfb[vk->nbfb++] = fb;                            // destroyed once the batch has run (the pass keeps using it until then)
    const VkFramebuffer fbh = fb; fb = VK_NULL_HANDLE;
    if (!vk->rcb) {
        VkCommandBufferAllocateInfo cba = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = vk->pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
        if (vk->AllocateCommandBuffers(vk->dev, &cba, &vk->rcb) != VK_SUCCESS) { vk->rcb = VK_NULL_HANDLE; goto done; }
    }
    cb = vk->rcb;
    if (!vk->brec) {
        vk->ResetCommandBuffer(cb, 0);
        VkCommandBufferBeginInfo cbb = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
        if (vk->BeginCommandBuffer(cb, &cbb) != VK_SUCCESS) goto done;
        batch_started(vk, vk->rcb);
    }
    for (unsigned i = 0; i < nin; i++) batch_hold(vk, in[i]);
    for (unsigned i = 0; i < nout; i++) batch_hold(vk, out[i]);
    images_in(vk, cb, in, nin);
    {   // Experiment switch /Users/Shared/rednavi-fullbarrier: a full memory barrier before every pass (host writes and every earlier GPU write made visible to everything)
        static int full = -1;
        if (full < 0) full = access("/Users/Shared/rednavi-fullbarrier", F_OK) == 0;
        if (full) {
            VkMemoryBarrier fb_ = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_HOST_WRITE_BIT, .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT};
            vk->CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT | VK_PIPELINE_STAGE_HOST_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &fb_, 0, NULL, 0, NULL);
        }
    }
    int clears = 0;
    for (unsigned i = 0; i < nt; i++) clears |= targets[i].clear != 0;
    const int areaClears = clears && partial;      // cleared inside the render pass, over the area
    if (areaClears) clears = 0;
    VkMemoryBarrier tt = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_HOST_WRITE_BIT, .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT};
    if (clears) {
        vk->CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_HOST_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &tt, 0, NULL, 0, NULL);
        for (unsigned i = 0; i < nt; i++) {
            if (!targets[i].clear) continue;
            VkClearColorValue cc;
            clear_value(targets[i].image, targets[i].color, &cc);
            VkImageSubresourceRange rg = {VK_IMAGE_ASPECT_COLOR_BIT, scr[i] ? 0 : targets[i].image->blevel, 1, scr[i] ? 0 : targets[i].image->bslice, scr[i] ? VK_REMAINING_ARRAY_LAYERS : (targets[i].image->blayers ? targets[i].image->blayers : VK_REMAINING_ARRAY_LAYERS)};
            vk->CmdClearColorImage(cb, scr[i] ? scr[i]->img : targets[i].image->img, VK_IMAGE_LAYOUT_GENERAL, &cc, 1, &rg);
        }
    }
    if (dt) depth_prepare(vk, cb, dt);
    VkMemoryBarrier toGfx = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                             .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_HOST_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_SHADER_WRITE_BIT,
                             .dstAccessMask = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_VERTEX_ATTRIBUTE_READ_BIT | VK_ACCESS_INDEX_READ_BIT | VK_ACCESS_UNIFORM_READ_BIT};   // also covers sampled GENERAL images written by an earlier graphics pass
    vk->CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_HOST_BIT | VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT,
                           VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT,
                           0, 1, &toGfx, 0, NULL, 0, NULL);
    VkRenderPassBeginInfo rbi = {.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO, .renderPass = p0->rp, .framebuffer = fbh, .renderArea = {{0, 0}, {AW, AH}}};
    int rq = -1;      // /Users/Shared/rednavi-prof: the time the card spends on the pass, under the name rn_vk_prof_name (inside an open batch, where the results are read when it has run)
    if (vk->brec && rn_switch(&g_sw_prof, "/Users/Shared/rednavi-prof") && vk->nq < 256) {
        if (!vk->qp) {
            VkQueryPoolCreateInfo qpi = {.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, .queryType = VK_QUERY_TYPE_TIMESTAMP, .queryCount = 512};
            if (vk->CreateQueryPool(vk->dev, &qpi, NULL, &vk->qp) != VK_SUCCESS) vk->qp = VK_NULL_HANDLE;
            VkPhysicalDeviceProperties pr; vk->GetPhysicalDeviceProperties(vk->pd, &pr); vk->tsPeriod = pr.limits.timestampPeriod;
        }
        if (vk->qp) {
            rq = (int)vk->nq++;
            vk->qrec[rq].kernel = prof_slot(rn_vk_prof_name ? rn_vk_prof_name : "pass");
            memset(vk->qrec[rq].mem, 0, sizeof(vk->qrec[rq].mem));
            vk->CmdResetQueryPool(cb, vk->qp, 2 * (uint32_t)rq, 2);
            vk->CmdWriteTimestamp(cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, vk->qp, 2 * (uint32_t)rq);
        }
    }
    const int firstFeedbackSnapshot = colorFeedback.snapshot && draw_samples_image(&draws[0], colorFeedback.target, 1);
    if (!areaClears && firstFeedbackSnapshot)
        snapshot_color_feedback(vk, cb, colorFeedback.target, colorFeedback.snapshot);
    vk->CmdBeginRenderPass(cb, &rbi, VK_SUBPASS_CONTENTS_INLINE);
    if (areaClears) {
        VkClearAttachment ca[8]; uint32_t nca = 0;
        for (unsigned i = 0; i < nt; i++) if (targets[i].clear) {          // in the format of the attachment's view: the colour as Metal gave it
            ca[nca] = (VkClearAttachment){.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT, .colorAttachment = i};
            memcpy(ca[nca].clearValue.color.float32, targets[i].color, sizeof(ca[nca].clearValue.color.float32));
            nca++;
        }
        const VkClearRect cr = {.rect = {{0, 0}, {AW, AH}}, .baseArrayLayer = 0, .layerCount = 1};
        vk->CmdClearAttachments(cb, nca, ca, 1, &cr);
        static int said; if (rn_log && said++ < 8) rn_log("rn_vk: pass with a render area of %ux%u in %ux%u targets: cleared over the area only", AW, AH, W, H);
        if (firstFeedbackSnapshot) {
            vk->CmdEndRenderPass(cb);
            snapshot_color_feedback(vk, cb, colorFeedback.target, colorFeedback.snapshot);
            vk->CmdBeginRenderPass(cb, &rbi, VK_SUBPASS_CONTENTS_INLINE);
        }
    }
    const int snapOn = rn_vk_snap_on && nt && !targets[0].image->base && (targets[0].image->fmt == VK_FORMAT_B8G8R8A8_UNORM || (rn_vk_snap_small && targets[0].image->fmt == VK_FORMAT_R8G8B8A8_UNORM)) && ((unsigned long)W * H >= 200000 && (unsigned long)W * H <= 1500000 || rn_vk_snap_small);   // rn_vk_snap_small: the small passes of the window shadow, every draw
    int prevFeedback = 0;
    VkViewport setVp; VkRect2D setSc; float setBc[4];      // the viewport, scissor and blend colour of the draw before
    for (unsigned d = 0; d < nd; d++) {
        const rn_vk_draw *dr = &draws[d];
        const int feedback = samples_target(dr, targets, nt);
        if (d && (feedback || prevFeedback)) {          // the render pass is restarted (LOAD) around a draw that reads the target, with the writes made visible
            vk->CmdEndRenderPass(cb);
            if (feedback && colorFeedback.snapshot && draw_samples_image(dr, colorFeedback.target, 1)) {
                snapshot_color_feedback(vk, cb, colorFeedback.target, colorFeedback.snapshot);
            } else {
                VkMemoryBarrier fb2 = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
                                       .dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT};
                vk->CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT,
                                       0, 1, &fb2, 0, NULL, 0, NULL);
            }
            vk->CmdBeginRenderPass(cb, &rbi, VK_SUBPASS_CONTENTS_INLINE);
        }
        prevFeedback = feedback;
        {   // An execution-only barrier between the draws of one pass. Without it the nine slice draws of a window shadow shape
            // (one shared vertex buffer, one pipeline) can run with the previous draw's vertex data: the top edge came out as a
            // stretched copy of the corner (RX 7800 XT, RADV; reproduced offline with tools/rn_replay.c, RN_ONEPASS). Any barrier
            // fixes it, this is the cheapest tested one. EXPERIMENTAL: the root cause inside the driver is not known, the scope (every
            // draw of every pass) and the cost are not measured. RN_VK_DRAWSYNC=0 turns it off.
            static int ds = -1; if (ds < 0) ds = getenv("RN_VK_DRAWSYNC") ? atoi(getenv("RN_VK_DRAWSYNC")) : 1;
            if (d && ds) vk->CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_VERTEX_INPUT_BIT, VK_PIPELINE_STAGE_VERTEX_INPUT_BIT, 0, 0, NULL, 0, NULL, 0, NULL);
        }
        {   // A colour barrier before a blended draw that follows other draws of the pass. Vulkan's rasterization order should already order
            // overlapping blends; on Navi 33 with the Darwin RADV bridge they came out with rectangular corruption without it, and the barrier
            // removed it (found by darrenintr, offscreen CoreAnimation test, 23 of 1200 frames bad before, 0 after). Here on every
            // card, because the 7800 XT shows rectangular grey bars in the tab strip of Brave too: UNVERIFIED that it is the same defect.
            // The root cause in the driver is not known. RN_VK_BLENDSYNC=0 turns it off.
            static int bs = -1; if (bs < 0) bs = getenv("RN_VK_BLENDSYNC") ? atoi(getenv("RN_VK_BLENDSYNC")) : 1;
            if (d && bs && dr->pipe->blended && !(feedback || prevFeedback)) {
                VkMemoryBarrier mb = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                                      .dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT};
                vk->CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_DEPENDENCY_BY_REGION_BIT, 1, &mb, 0, NULL, 0, NULL);
            }
        }
        // State the draw before has set already is not set again (idea: darrenintr, 6b7bd19). Every pipeline of a pass has the same dynamic state (the depth states go with p->depth,
        // checked above), and it survives the restarts of the render pass, which stay in this command buffer.
        const rn_vk_draw *pv = d ? &draws[d - 1] : NULL;
        if (!pv || pv->pipe != dr->pipe) vk->CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, dr->pipe->pipe);
        if (!pv || pv->pipe != dr->pipe || memcmp(&sets[3 * d], &sets[3 * (d - 1)], 2 * sizeof(*sets))) vk->CmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, dr->pipe->pl, 0, 2, &sets[3 * d], 0, NULL);
        if (dr->pipe->n_in) {                           // framebuffer fetch: the earlier draws' colour writes at this pixel are made visible to the input attachment read (same-subpass self dependency)
            if (d) {
                VkMemoryBarrier mb = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, .dstAccessMask = VK_ACCESS_INPUT_ATTACHMENT_READ_BIT};
                vk->CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_DEPENDENCY_BY_REGION_BIT, 1, &mb, 0, NULL, 0, NULL);
            }
            vk->CmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, dr->pipe->pl, 3, 1, &sets[3 * d + 2], 0, NULL);
        }
        // Metal's clip space is y-up, Vulkan's y-down: the viewport is flipped (origin at the bottom, negative height)
        const double *v = dr->viewport;
        VkViewport vp = dr->has_viewport ? (VkViewport){(float)v[0], (float)(v[1] + v[3]), (float)v[2], (float)-v[3], (float)v[4], (float)v[5]} : (VkViewport){0, (float)H, (float)W, -(float)H, 0.0f, 1.0f};
        VkRect2D sc = dr->has_scissor ? (VkRect2D){{(int32_t)dr->scissor[0], (int32_t)dr->scissor[1]}, {dr->scissor[2], dr->scissor[3]}} : (VkRect2D){{0, 0}, {W, H}};
        const float *bc = dr->has_blend_color ? dr->blend_color : (const float[4]){0, 0, 0, 0};
        if (!pv || memcmp(&vp, &setVp, sizeof(vp))) { vk->CmdSetViewport(cb, 0, 1, &vp); setVp = vp; }
        if (!pv || memcmp(&sc, &setSc, sizeof(sc))) { vk->CmdSetScissor(cb, 0, 1, &sc); setSc = sc; }
        if (!pv || memcmp(bc, setBc, sizeof(setBc))) { vk->CmdSetBlendConstants(cb, bc); memcpy(setBc, bc, sizeof(setBc)); }
        if (dr->pipe->depth && (!pv || memcmp(&pv->ds, &dr->ds, sizeof(dr->ds)))) {                          // Metal's depth stencil state (compare functions and stencil operations have Vulkan's numbers)
            const rn_vk_ds *z = &dr->ds;
            vk->CmdSetDepthTestEnableEXT(cb, z->depth_test ? VK_TRUE : VK_FALSE);
            vk->CmdSetDepthWriteEnableEXT(cb, z->depth_write ? VK_TRUE : VK_FALSE);
            vk->CmdSetDepthCompareOpEXT(cb, (VkCompareOp)z->depth_cmp);
            const int st = dr->pipe->stencil && z->stencil_test;
            vk->CmdSetStencilTestEnableEXT(cb, st ? VK_TRUE : VK_FALSE);
            if (st) {
                const rn_vk_stencil_face *fc[2] = {&z->front, &z->back};
                static const VkStencilFaceFlags face[2] = {VK_STENCIL_FACE_FRONT_BIT, VK_STENCIL_FACE_BACK_BIT};
                for (int f = 0; f < 2; f++) {
                    vk->CmdSetStencilOpEXT(cb, face[f], (VkStencilOp)fc[f]->fail, (VkStencilOp)fc[f]->pass, (VkStencilOp)fc[f]->depth_fail, (VkCompareOp)fc[f]->cmp);
                    vk->CmdSetStencilCompareMask(cb, face[f], fc[f]->read_mask);
                    vk->CmdSetStencilWriteMask(cb, face[f], fc[f]->write_mask);
                    vk->CmdSetStencilReference(cb, face[f], fc[f]->ref);
                }
            }
        }
        for (unsigned i = 0; i < dr->pipe->nvl; i++) {
            const rn_vk_vbuf *vbf = dr->vbufs ? &dr->vbufs[dr->pipe->vlbind[i]] : NULL;
            if (!vbf || !vbf->buffer || vbf->offset >= vbf->buffer->size) { vk->CmdEndRenderPass(cb); rc = 6; goto done; }
            VkBuffer vbuf = vbf->buffer->buf;
            VkDeviceSize voff = vbf->offset;
            const rn_vk_vbuf *pb = pv && pv->pipe == dr->pipe ? &pv->vbufs[dr->pipe->vlbind[i]] : NULL;
            if (pb && pb->buffer == vbf->buffer && pb->offset == voff) continue;
            vk->CmdBindVertexBuffers(cb, dr->pipe->vlbind[i], 1, &vbuf, &voff);
        }
        if (dr->index_buffer) {
            if (dr->index_offset >= dr->index_buffer->size) { vk->CmdEndRenderPass(cb); rc = 4; goto done; }
            vk->CmdBindIndexBuffer(cb, dr->index_buffer->buf, dr->index_offset, dr->index32 ? VK_INDEX_TYPE_UINT32 : VK_INDEX_TYPE_UINT16);
            vk->CmdDrawIndexed(cb, dr->vertex_count, dr->instance_count, 0, dr->base_vertex, dr->first_instance);
        } else
            vk->CmdDraw(cb, dr->vertex_count, dr->instance_count, dr->first_vertex, dr->first_instance);
        if (snapOn && d + 1 < nd && (d < 6 || d % 16 == 0 || rn_vk_snap_small)) {   // pass capture: the target after this draw (the pass restarts with LOAD, as around a feedback draw)
            vk->CmdEndRenderPass(cb);
            snap_record(vk, cb, scr[0] ? scr[0] : targets[0].image, d);
            vk->CmdBeginRenderPass(cb, &rbi, VK_SUBPASS_CONTENTS_INLINE);
        }
    }
    vk->CmdEndRenderPass(cb);
    if (rq >= 0) vk->CmdWriteTimestamp(cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, vk->qp, 2 * (uint32_t)rq + 1);
    {   // the scratch attachments go into their targets (scratch_for_cleared_target)
        int any = 0;
        for (unsigned i = 0; i < nt; i++) any |= scr[i] && !targets[i].discard;
        if (any) {
            VkMemoryBarrier toCopy = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT,
                                      .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT};   // the draws have read the targets (write after read) and written the scratch images
            vk->CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_VERTEX_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &toCopy, 0, NULL, 0, NULL);
            for (unsigned i = 0; i < nt; i++) {
                if (!scr[i] || targets[i].discard) continue;
                VkImageCopy rgn = {.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, targets[i].image->blevel, targets[i].image->bslice, 1}, .extent = {AW, AH, 1}};
                vk->CmdCopyImage(cb, scr[i]->img, VK_IMAGE_LAYOUT_GENERAL, targets[i].image->img, VK_IMAGE_LAYOUT_GENERAL, 1, &rgn);
            }
            VkMemoryBarrier fromCopy = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
                                        .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_HOST_READ_BIT};
            vk->CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT | VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &fromCopy, 0, NULL, 0, NULL);
        }
    }
    if (snapOn) snap_record(vk, cb, targets[0].image, nd - 1);
    VkMemoryBarrier fromGfx = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
                               .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_HOST_READ_BIT};   // the next pass of the batch reads or blends over what this one drew   // host read: a target over an IOSurface's own memory is read by the CPU and by other processes
    vk->CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &fromGfx, 0, NULL, 0, NULL);
    record_resolves(vk, cb, targets, nt);
    images_mark_gpu(out, nout);
    rc = 0;                                      // submitted and waited for at the end of the batch
    if (rn_switch(&g_sw_passsubmit, "/Users/Shared/rednavi-passsubmit")) rc = batch_flush(vk);
done:
    if (fb) vk->DestroyFramebuffer(vk->dev, fb, NULL);
    free(sets); free(in); free(out); free(w); free(bi); free(ii);
    pthread_mutex_unlock(&g_bmu);
    return rc;
}

// Latency of the submit and wait path with no work in the command buffer: what one render pass costs the compositor before the card has done anything. Logs min / average / max over n round trips.
void rn_vk_latency_probe(rn_vk *vk, unsigned n, double *min_us, double *avg_us, double *max_us) {
    *min_us = *avg_us = *max_us = 0;
    VkCommandBuffer cb = VK_NULL_HANDLE; VkFence fence = VK_NULL_HANDLE;
    VkCommandBufferAllocateInfo cba = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = vk->pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
    if (vk->AllocateCommandBuffers(vk->dev, &cba, &cb) != VK_SUCCESS) return;
    VkFenceCreateInfo fci = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    if (vk->CreateFence(vk->dev, &fci, NULL, &fence) != VK_SUCCESS) goto out;
    mach_timebase_info_data_t tb; mach_timebase_info(&tb);
    double sum = 0, mn = 1e9, mx = 0; unsigned ok = 0;
    for (unsigned i = 0; i < n; i++) {
        VkCommandBufferBeginInfo cbb = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
        vk->ResetCommandBuffer(cb, 0);
        if (vk->BeginCommandBuffer(cb, &cbb) != VK_SUCCESS || vk->EndCommandBuffer(cb) != VK_SUCCESS) break;
        vk->ResetFences(vk->dev, 1, &fence);
        VkSubmitInfo si = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cb};
        const uint64_t t0 = mach_absolute_time();
        if (rn_qsubmit(vk, vk->queue, 1, &si, fence) != VK_SUCCESS) break;
        if (vk->WaitForFences(vk->dev, 1, &fence, VK_TRUE, 2000000000ull) != VK_SUCCESS) break;
        const double us = (double)(mach_absolute_time() - t0) * tb.numer / tb.denom / 1e3;
        sum += us; if (us < mn) mn = us; if (us > mx) mx = us; ok++;
    }
    if (ok) { *min_us = mn; *avg_us = sum / ok; *max_us = mx; }
out:
    if (fence) vk->DestroyFence(vk->dev, fence, NULL);
    vk->FreeCommandBuffers(vk->dev, vk->pool, 1, &cb);
}

// Bulk transfer time of a 1920 x 1080 BGRA image between host memory and the card (a copy command, not shader accesses): upload = host staging to the image, download = the image to
// the host staging. Milliseconds per copy, averaged over n copies; compares with the 3 to 5 ms a compositor pass takes with its surfaces in system memory.
void rn_vk_bandwidth_probe(rn_vk *vk, int format, unsigned n, double *up_ms, double *down_ms) {
    *up_ms = *down_ms = 0;
    rn_vk_image *im = rn_vk_image_create(vk, format, 1920, 1080);
    if (!im) return;
    mach_timebase_info_data_t tb; mach_timebase_info(&tb);
    double up = 0, down = 0;
    for (unsigned i = 0; i < n; i++) {
        VkCommandBuffer cb = VK_NULL_HANDLE; VkFence fence = VK_NULL_HANDLE;
        VkCommandBufferAllocateInfo cba = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = vk->pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
        VkFenceCreateInfo fci = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        if (vk->AllocateCommandBuffers(vk->dev, &cba, &cb) != VK_SUCCESS) break;
        VkCommandBufferBeginInfo cbb = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
        rn_vk_image *one[1] = {im};
        im->dirty = 1;
        if (vk->BeginCommandBuffer(cb, &cbb) == VK_SUCCESS) {
            images_in(vk, cb, one, 1);
            if (vk->EndCommandBuffer(cb) == VK_SUCCESS && vk->CreateFence(vk->dev, &fci, NULL, &fence) == VK_SUCCESS) {
                VkSubmitInfo si = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cb};
                const uint64_t t0 = mach_absolute_time();
                if (rn_qsubmit(vk, vk->queue, 1, &si, fence) == VK_SUCCESS) vk->WaitForFences(vk->dev, 1, &fence, VK_TRUE, 2000000000ull);
                up += (double)(mach_absolute_time() - t0) * tb.numer / tb.denom / 1e6;
            }
        }
        if (fence) vk->DestroyFence(vk->dev, fence, NULL);
        vk->FreeCommandBuffers(vk->dev, vk->pool, 1, &cb);
        im->gpudirty = 1;
        const uint64_t t1 = mach_absolute_time();
        image_readback_now(vk, im);
        down += (double)(mach_absolute_time() - t1) * tb.numer / tb.denom / 1e6;
    }
    *up_ms = up / n; *down_ms = down / n;
    rn_vk_image_destroy(vk, im);
}

// A symbol of the Vulkan driver library (it is loaded RTLD_LOCAL): the bridge's scanout and present helpers.
void *rn_vk_symbol(rn_vk *vk, const char *name) { return vk && vk->lib ? dlsym(vk->lib, name) : NULL; }

// 0: incompatible, 1: raw vkCmdCopyImage (same format or sRGB/UNORM pair with identical bit layout),
// 2: hardware vkCmdBlitImage format conversion (e.g. CoreDisplay 10-bit BGR10A2 scanout -> 8-bit BGRA8 display surface).
static int copy_is_int_fmt(int rnfmt) {
    switch (rnfmt) {
    case RN_VK_R32U: case RN_VK_R32I: case RN_VK_RGBA8U: case RN_VK_RGBA8I: case RN_VK_RG16U: case RN_VK_RG16I:
    case RN_VK_RGBA16U: case RN_VK_RGBA16I: case RN_VK_RGBA32U: case RN_VK_RGBA32I:
    case RN_VK_R8U: case RN_VK_R8I: case RN_VK_RG8U: case RN_VK_RG8I: case RN_VK_R16U: case RN_VK_R16I:
    case RN_VK_RG32U: case RN_VK_RG32I: return 1;
    default: return 0;
    }
}
static int copy_mode(rn_vk *vk, const rn_vk_image *src, const rn_vk_image *dst) {
    if (!src || !dst || src->w != dst->w || src->h != dst->h || RN_IMG_MS(src) || RN_IMG_MS(dst)) return 0;
    if (src->fmt == dst->fmt) return 1;
    if ((src->fmt == VK_FORMAT_B8G8R8A8_UNORM && dst->fmt == VK_FORMAT_B8G8R8A8_SRGB) ||
        (src->fmt == VK_FORMAT_B8G8R8A8_SRGB && dst->fmt == VK_FORMAT_B8G8R8A8_UNORM) ||
        (src->fmt == VK_FORMAT_R8G8B8A8_UNORM && dst->fmt == VK_FORMAT_R8G8B8A8_SRGB) ||
        (src->fmt == VK_FORMAT_R8G8B8A8_SRGB && dst->fmt == VK_FORMAT_R8G8B8A8_UNORM)) return 1;
    if (!vk || !vk->CmdBlitImage || copy_is_int_fmt(src->rnfmt) || copy_is_int_fmt(dst->rnfmt)) return 0;
    VkFormatProperties sfp, dfp;
    vk->GetPhysicalDeviceFormatProperties(vk->pd, src->fmt, &sfp);
    vk->GetPhysicalDeviceFormatProperties(vk->pd, dst->fmt, &dfp);
    const VkFormatFeatureFlags sf = src->hostmem ? sfp.linearTilingFeatures : sfp.optimalTilingFeatures;
    const VkFormatFeatureFlags df = dst->hostmem ? dfp.linearTilingFeatures : dfp.optimalTilingFeatures;
    return ((sf & VK_FORMAT_FEATURE_BLIT_SRC_BIT) && (df & VK_FORMAT_FEATURE_BLIT_DST_BIT)) ? 2 : 0;
}
// Copies the whole of one image to another of the same size on the card (both stay in GENERAL layout), submitted and waited for. For a render result in VRAM into the
// display's own surface: the copy runs at memory speed, with no PCIe traffic when the destination is VRAM. Different color formats (e.g. BGR10A2 <-> BGRA8) use vkCmdBlitImage. 0 on success.
static void record_copy(rn_vk *vk, VkCommandBuffer cb, rn_vk_image *src, rn_vk_image *dst, int mode) {
    rn_vk_image *both[2] = {src, dst};
    images_in(vk, cb, both, 2);
    VkMemoryBarrier toCopy = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_HOST_WRITE_BIT,
                              .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT};
    vk->CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &toCopy, 0, NULL, 0, NULL);
    uint32_t nl = src->levels < dst->levels ? src->levels : dst->levels;
    if (nl < 1) nl = 1;
    if (nl > 16) nl = 16;
    if (mode == 2) {
        VkImageBlit bl[16];
        for (uint32_t l = 0; l < nl; l++) {
            const int32_t lw = (int32_t)lvl_dim(src->w, l), lh = (int32_t)lvl_dim(src->h, l);
            bl[l] = (VkImageBlit){.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, src->blevel + l, 0, 1}, .srcOffsets = {{0, 0, 0}, {lw, lh, 1}},
                                  .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, dst->blevel + l, 0, 1}, .dstOffsets = {{0, 0, 0}, {lw, lh, 1}}};
        }
        vk->CmdBlitImage(cb, src->img, VK_IMAGE_LAYOUT_GENERAL, dst->img, VK_IMAGE_LAYOUT_GENERAL, nl, bl, VK_FILTER_NEAREST);
    } else {
        VkImageCopy rg[16];
        for (uint32_t l = 0; l < nl; l++) rg[l] = (VkImageCopy){.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, src->blevel + l, 0, 1}, .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, dst->blevel + l, 0, 1}, .extent = {lvl_dim(src->w, l), lvl_dim(src->h, l), 1}};
        vk->CmdCopyImage(cb, src->img, VK_IMAGE_LAYOUT_GENERAL, dst->img, VK_IMAGE_LAYOUT_GENERAL, nl, rg);
    }
    images_mark_gpu(&dst, 1);                    // the destination's host copy is older than the image now: without the mark a later host access worked on the old pixels and uploaded them again
    VkMemoryBarrier done_ = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .dstAccessMask = VK_ACCESS_HOST_READ_BIT | VK_ACCESS_MEMORY_READ_BIT};
    vk->CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &done_, 0, NULL, 0, NULL);
}
int rn_vk_image_copy(rn_vk *vk, rn_vk_image *src, rn_vk_image *dst) {
    const int mode = copy_mode(vk, src, dst);
    if (!mode) return 6;   // a multisample image is copied only by a resolve
    batch_lock();                                // the command pool and the queue are single: also when the caller is not the committing thread
    batch_flush(vk);
    g_readback_vk = vk;                          // a copy can be the first thing a process does on the card: the destination must be readable afterwards
    VkCommandBuffer cb = VK_NULL_HANDLE; VkFence fence = VK_NULL_HANDLE; int rc = 2;
    VkCommandBufferAllocateInfo cba = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = vk->pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
    if (vk->AllocateCommandBuffers(vk->dev, &cba, &cb) != VK_SUCCESS) { batch_unlock(); return 2; }
    VkCommandBufferBeginInfo cbb = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    if (vk->BeginCommandBuffer(cb, &cbb) != VK_SUCCESS) goto done;
    record_copy(vk, cb, src, dst, mode);
    if (vk->EndCommandBuffer(cb) != VK_SUCCESS) goto done;
    VkFenceCreateInfo fci = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    if (vk->CreateFence(vk->dev, &fci, NULL, &fence) != VK_SUCCESS) goto done;
    VkSubmitInfo si = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cb};
    if (rn_qsubmit(vk, vk->queue, 1, &si, fence) != VK_SUCCESS) goto done;
    rc = vk->WaitForFences(vk->dev, 1, &fence, VK_TRUE, 8000000000ull) == VK_SUCCESS ? 0 : 3;
done:
    if (fence) vk->DestroyFence(vk->dev, fence, NULL);
    vk->FreeCommandBuffers(vk->dev, vk->pool, 1, &cb);
    batch_unlock();
    return rc;
}
// rn_vk_batch_copy for a batch that may not be recording yet: it is begun; without an open batch the copy is submitted and waited for.
// The pages of an image over host memory (rn_vk_image_from_host) as a buffer, made at the first use, for the copies that go through VRAM (bounce_for). Under the batch lock.
static rn_vk_buffer *host_image_buffer(rn_vk *vk, rn_vk_image *im) {
    if (im->over || !im->hostmem || im->base || !im->mem) return im->over;
    rn_vk_buffer *b = calloc(1, sizeof(*b));
    if (!b) return NULL;
    b->size = im->hostpitch * im->h;
    b->sub = 1;
    VkBufferCreateInfo bci = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = b->size, .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, .sharingMode = VK_SHARING_MODE_EXCLUSIVE};
    if (vk->CreateBuffer(vk->dev, &bci, NULL, &b->buf) != VK_SUCCESS) { free(b); return NULL; }
    VkMemoryRequirements mr, ir;
    vk->GetBufferMemoryRequirements(vk->dev, b->buf, &mr);
    vk->GetImageMemoryRequirements(vk->dev, im->img, &ir);                                  // from_host checked that the image fits the surface
    if (b->size > ir.size || vk->BindBufferMemory(vk->dev, b->buf, im->mem, 0) != VK_SUCCESS) { vk->DestroyBuffer(vk->dev, b->buf, NULL); free(b); return NULL; }
    return im->over = b;
}
int rn_vk_batch_copy_open(rn_vk *vk, rn_vk_image *src, rn_vk_image *dst) {
    const int mode = copy_mode(vk, src, dst);
    if (!mode) return 6;
    batch_lock();
    if (mode == 1 && src->hostmem != dst->hostmem) {
        rn_vk_image *host = src->hostmem ? src : dst, *card = src->hostmem ? dst : src;
        rn_vk_buffer *b = bounce_for(vk, host, host->hostpitch, 0, host->w, host->h, NULL, NULL) ? host_image_buffer(vk, host) : NULL;
        if (b && rn_vk_batch_host_copy(vk, card, b, 0, host->hostpitch, 0, 0, host->w, host->h, src->hostmem) == 0) { batch_hold(vk, host); batch_unlock(); return 0; }
    }
    VkCommandBuffer cb = batch_cb(vk);
    if (cb) { record_copy(vk, cb, src, dst, mode); batch_hold(vk, src); batch_hold(vk, dst); }
    batch_unlock();
    return cb ? 0 : rn_vk_image_copy(vk, src, dst);
}
// The same copy recorded at the end of the open batch: it runs on the card after the passes, in the same submit.
int rn_vk_batch_copy(rn_vk *vk, rn_vk_image *src, rn_vk_image *dst) {
    const int mode = copy_mode(vk, src, dst);
    if (!mode) return 6;   // a multisample image is copied only by a resolve
    if (!vk->brec) return rn_vk_image_copy(vk, src, dst);
    record_copy(vk, vk->rcb, src, dst, mode);
    batch_hold(vk, src); batch_hold(vk, dst);
    return 0;
}

static void record_copy_region(rn_vk *vk, VkCommandBuffer cb, rn_vk_image *src, rn_vk_image *dst, uint32_t sx, uint32_t sy, uint32_t dx, uint32_t dy, uint32_t w, uint32_t h) {
    rn_vk_image *sroot = src->base ? src->base : src, *droot = dst->base ? dst->base : dst;
    if (dx == 0 && dy == 0 && w == droot->w && h == droot->h && droot->d <= 1 && !droot->array && !droot->hostmem && (droot->levels <= 1 || (!droot->initialized && droot->unzeroed))) {
        droot->dirty = 0; __atomic_store_n(&droot->unzeroed, 0, __ATOMIC_RELEASE);
    }
    rn_vk_image *both[2] = {sroot, droot};
    images_in(vk, cb, both, 2);
    VkMemoryBarrier toCopy = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_HOST_WRITE_BIT,
                              .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT};
    vk->CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &toCopy, 0, NULL, 0, NULL);
    VkImageCopy rg = {.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, src->blevel, src->bslice, 1}, .srcOffset = {(int32_t)sx, (int32_t)sy, 0}, .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, dst->blevel, dst->bslice, 1}, .dstOffset = {(int32_t)dx, (int32_t)dy, 0}, .extent = {w, h, 1}};
    vk->CmdCopyImage(cb, sroot->img, VK_IMAGE_LAYOUT_GENERAL, droot->img, VK_IMAGE_LAYOUT_GENERAL, 1, &rg);
    images_mark_gpu(&droot, 1);
    const VkAccessFlags dstAcc = droot->hostmem ? (VK_ACCESS_HOST_READ_BIT | VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_SHADER_READ_BIT) : (VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT);
    const VkPipelineStageFlags dstStage = droot->hostmem ? (VK_PIPELINE_STAGE_ALL_COMMANDS_BIT | VK_PIPELINE_STAGE_HOST_BIT) : VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    VkMemoryBarrier done_ = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .dstAccessMask = dstAcc};
    vk->CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, dstStage, 0, 1, &done_, 0, NULL, 0, NULL);
}
// A rectangle of one image into another of a size-compatible format on the card (a blit between surfaces): both stay in GENERAL layout. Inside an open batch it is recorded there; otherwise it is submitted and waited for. 0 on success.
int rn_vk_image_copy_region(rn_vk *vk, rn_vk_image *src, rn_vk_image *dst, uint32_t sx, uint32_t sy, uint32_t dx, uint32_t dy, uint32_t w, uint32_t h) {
    if (!src || !dst) return 6;
    rn_vk_image *sroot = src->base ? src->base : src, *droot = dst->base ? dst->base : dst;
    if ((sroot == droot && src->blevel == dst->blevel && src->bslice == dst->bslice) || !copy_region_compat(src, dst) || RN_IMG_MS(sroot) || RN_IMG_MS(droot) || sx + w > src->w || sy + h > src->h || dx + w > dst->w || dy + h > dst->h) return 6;
    batch_lock();
    if (vk->bopen > 0) {                         // a batch is open: the copy is recorded after its passes and runs in the same submit, in order
        VkCommandBuffer bcb = batch_cb(vk);
        if (bcb) {
            record_copy_region(vk, bcb, src, dst, sx, sy, dx, dy, w, h);
            batch_hold(vk, sroot); batch_hold(vk, droot);
            batch_unlock();
            return 0;
        }
    }
    VkCommandBuffer cb = VK_NULL_HANDLE; VkFence fence = VK_NULL_HANDLE; int rc = 2;
    VkCommandBufferAllocateInfo cba = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = vk->pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
    if (vk->AllocateCommandBuffers(vk->dev, &cba, &cb) != VK_SUCCESS) { batch_unlock(); return 2; }
    VkCommandBufferBeginInfo cbb = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    if (vk->BeginCommandBuffer(cb, &cbb) != VK_SUCCESS) goto done;
    record_copy_region(vk, cb, src, dst, sx, sy, dx, dy, w, h);
    if (vk->EndCommandBuffer(cb) != VK_SUCCESS) goto done;
    VkFenceCreateInfo fci = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    if (vk->CreateFence(vk->dev, &fci, NULL, &fence) != VK_SUCCESS) goto done;
    VkSubmitInfo si = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cb};
    if (rn_qsubmit(vk, vk->queue, 1, &si, fence) != VK_SUCCESS) goto done;
    rc = vk->WaitForFences(vk->dev, 1, &fence, VK_TRUE, 8000000000ull) == VK_SUCCESS ? 0 : 3;
done:
    if (fence) vk->DestroyFence(vk->dev, fence, NULL);
    vk->FreeCommandBuffers(vk->dev, vk->pool, 1, &cb);
    batch_unlock();
    return rc;
}

uint32_t rn_vk_image_levels(rn_vk_image *im) { return im->levels ? im->levels : 1; }
size_t rn_vk_image_level_offset(rn_vk_image *im, uint32_t level) { rn_vk_image *r = im->base ? im->base : im; return level_offset(r, im->blevel + level); }

// generateMipmaps: each level is blitted from the one above it (linear filter where the format allows it, else nearest), all layers at once. What the host wrote goes in first; the
// host copy is older afterwards and is read back when the host looks. Inside an open batch it is recorded there, in order; otherwise it is submitted and waited for. 0 on success.
static void record_mips(rn_vk *vk, VkCommandBuffer cb, rn_vk_image *r) {
    rn_vk_image *one[1] = {r};
    images_in(vk, cb, one, 1);
    VkFormatProperties fp;
    vk->GetPhysicalDeviceFormatProperties(vk->pd, r->fmt, &fp);
    const VkFilter filter = (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT) ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    VkMemoryBarrier toBlit = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_HOST_WRITE_BIT,
                              .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT};
    vk->CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &toBlit, 0, NULL, 0, NULL);
    for (uint32_t l = 1; l < r->levels; l++) {
        VkImageBlit b = {.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, l - 1, 0, RN_IMG_LAYERS(r)}, .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, l, 0, RN_IMG_LAYERS(r)}};
        b.srcOffsets[1] = (VkOffset3D){(int32_t)lvl_dim(r->w, l - 1), (int32_t)lvl_dim(r->h, l - 1), r->array ? 1 : (int32_t)lvl_dim(r->d, l - 1)};
        b.dstOffsets[1] = (VkOffset3D){(int32_t)lvl_dim(r->w, l), (int32_t)lvl_dim(r->h, l), r->array ? 1 : (int32_t)lvl_dim(r->d, l)};
        vk->CmdBlitImage(cb, r->img, VK_IMAGE_LAYOUT_GENERAL, r->img, VK_IMAGE_LAYOUT_GENERAL, 1, &b, filter);
        VkMemoryBarrier step = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT};
        vk->CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &step, 0, NULL, 0, NULL);
    }
    images_mark_gpu(one, 1);
    VkMemoryBarrier done_ = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .dstAccessMask = VK_ACCESS_HOST_READ_BIT | VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_SHADER_READ_BIT};
    vk->CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT | VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &done_, 0, NULL, 0, NULL);
}
int rn_vk_image_gen_mips(rn_vk *vk, rn_vk_image *im) {
    if (!im) return 6;
    rn_vk_image *r = im->base ? im->base : im;
    if (r->levels < 2 || r->hostmem) return 0;
    batch_lock();
    g_readback_vk = vk;
    if (vk->bopen > 0) { VkCommandBuffer bcb = batch_cb(vk); if (bcb) { record_mips(vk, bcb, r); batch_hold(vk, r); batch_unlock(); return 0; } }
    VkCommandBuffer cb = VK_NULL_HANDLE; VkFence fence = VK_NULL_HANDLE; int rc = 2;
    VkCommandBufferAllocateInfo cba = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = vk->pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
    if (vk->AllocateCommandBuffers(vk->dev, &cba, &cb) != VK_SUCCESS) { batch_unlock(); return 2; }
    VkCommandBufferBeginInfo cbb = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    if (vk->BeginCommandBuffer(cb, &cbb) != VK_SUCCESS) goto done;
    record_mips(vk, cb, r);
    if (vk->EndCommandBuffer(cb) != VK_SUCCESS) goto done;
    VkFenceCreateInfo fci = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    if (vk->CreateFence(vk->dev, &fci, NULL, &fence) != VK_SUCCESS) goto done;
    VkSubmitInfo si = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cb};
    if (rn_qsubmit(vk, vk->queue, 1, &si, fence) != VK_SUCCESS) goto done;
    rc = vk->WaitForFences(vk->dev, 1, &fence, VK_TRUE, 8000000000ull) == VK_SUCCESS ? 0 : 3;
done:
    if (fence) vk->DestroyFence(vk->dev, fence, NULL);
    vk->FreeCommandBuffers(vk->dev, vk->pool, 1, &cb);
    batch_unlock();
    return rc;
}

int rn_vk_get_video_device_info(const rn_vk *vk, rn_vk_video_device_info *out) {
    (void)vk; (void)out;
    return 0;                                       // the shared device is opened without a video queue
}

int rn_vk_video_client_allowed(void) {
    const char *prog = getprogname();
    return !(prog && strcmp(prog, "WindowServer") == 0) && !getenv("RN_VIDEO_DISABLE");
}

uint32_t rn_vk_video_codec_ops(const rn_vk *vk) {
    if (!vk || !vk->gipa) return 0;
    PFN_vkGetPhysicalDeviceQueueFamilyProperties2 qfp2 = (PFN_vkGetPhysicalDeviceQueueFamilyProperties2)vk->gipa(vk->inst, "vkGetPhysicalDeviceQueueFamilyProperties2");
    if (!qfp2) return 0;
    uint32_t n = 0;
    qfp2(vk->pd, &n, NULL);
    if (n > 16) n = 16;
    VkQueueFamilyProperties2 qp[16];
    VkQueueFamilyVideoPropertiesKHR vp[16];
    for (uint32_t i = 0; i < n; i++) {
        vp[i] = (VkQueueFamilyVideoPropertiesKHR){.sType = VK_STRUCTURE_TYPE_QUEUE_FAMILY_VIDEO_PROPERTIES_KHR};
        qp[i] = (VkQueueFamilyProperties2){.sType = VK_STRUCTURE_TYPE_QUEUE_FAMILY_PROPERTIES_2, .pNext = &vp[i]};
    }
    qfp2(vk->pd, &n, qp);
    uint32_t ops = 0;
    for (uint32_t i = 0; i < n; i++)
        if (qp[i].queueFamilyProperties.queueFlags & VK_QUEUE_VIDEO_DECODE_BIT_KHR) ops |= vp[i].videoCodecOperations;
    return ops;
}
