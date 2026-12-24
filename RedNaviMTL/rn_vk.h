// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors

// A small layer over RADV for the Metal plug-in (docs/M6_METAL_ON_RADV.md). RADV's ICD library is opened directly with dlopen, without the Vulkan loader: the ICD only needs
// the system libraries and libzstd next to it (@loader_path), and vk_icdGetInstanceProcAddr gives every entry point. Nothing is opened until rn_vk_open(), so a process that only
// enumerates Metal devices (Dock, Core Animation clients that never encode) does not pay for it or open the kext's user client.
#pragma once
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct rn_vk rn_vk;
typedef struct rn_vk_buffer rn_vk_buffer;
typedef struct rn_vk_compute rn_vk_compute;

// dir: the directory with libvulkan_radeon.dylib (NULL: $RN_VK_DIR, else /Library/Application Support/RedNavi/vk). err receives a one-line reason on failure.
rn_vk *rn_vk_open(const char *dir, char *err, size_t errlen);
// The directory the libraries are looked for in: $RN_VK_DIR, else /Library/Application Support/RedNavi/vk.
const char *rn_vk_dir(void);
const char *rn_vk_image_last_error(void);          // why the last rn_vk_image_create failed on this thread
void rn_vk_close(rn_vk *vk);
const char *rn_vk_device_name(const rn_vk *vk);

typedef struct {
    char device_name[256];
    uint32_t vendor_id, device_id;
    uint32_t gpu_core_count;
    uint32_t sample_counts;
    uint32_t max_texel_buffer_elements;
    uint32_t min_texel_buffer_offset_alignment;
    uint32_t timestamp_valid_bits;
    uint32_t subgroup_size;
    uint32_t subgroup_ops;
    int supports_bc;
    int supports_mirror_clamp_to_edge;
    int supports_sampler_reduction_mode;
    int supports_dynamic_vstride;
    int supports_occlusion_query;
    int supports_multi_viewport;
    int supports_depth_bounds;
    int supports_ordered_fetch;
    int supports_d24s8;
    int supports_fp16;
    int supports_simd_group;
    int supports_simd_reduction;
    int supports_simd_shuffle;
    int supports_descriptor_indexing;
    int supports_buffer_device_address;
    int supports_pixel_interlock;
    int supports_barycentric;
    int supports_tessellation;
    int supports_mesh_shader;
    int supports_ray_tracing;
    int supports_sparse_residency;
    int supports_shading_rate;
    int supports_sample_locations;
    int supports_stencil_export;
    int supports_atomic_float;
    int supports_rw_texture_tier2;
    int supports_32bit_msaa;
    uint32_t max_uab_samplers;
    uint32_t max_uab_sampled_images;
    uint32_t max_custom_sample_positions;
    uint64_t device_local_memory_bytes;
    uint64_t max_storage_buffer_range;
    uint32_t video_codec_ops;
    uint32_t max_image_1d, max_image_2d, max_image_3d, max_image_cube, max_image_layers;
    uint32_t max_color_attachments, max_vertex_attributes;
    uint32_t max_compute_group_size[3], max_compute_invocations, max_compute_shared_memory;
    uint64_t buffer_offset_alignment;
} rn_vk_probe_info;

// Instance-only lightweight physical-device query (no VkDevice, VMID, or GART pages).
int rn_vk_probe(const char *dir, rn_vk_probe_info *out, char *err, size_t errlen);
int rn_vk_probe_supports_sample_count(const rn_vk_probe_info *info, uint32_t samples);
int rn_vk_probe_supports_ordered_fetch(const rn_vk_probe_info *info);

// Host-visible, host-coherent storage buffer, mapped for good.
rn_vk_buffer *rn_vk_buffer_create(rn_vk *vk, size_t bytes);
int rn_vk_buffer_is_vram(const rn_vk_buffer *b);   // made by rn_vk_buffer_create_vram (a heap's range: its parent's placement is not known here)
rn_vk_buffer *rn_vk_buffer_from_host(rn_vk *vk, void *ptr, size_t bytes);   // card-side view of page-aligned host memory (an IOSurface's), for rn_vk_batch_image_buffer; no CPU mapping; NULL: not possible
rn_vk_buffer *rn_vk_buffer_create_vram(rn_vk *vk, size_t bytes);   // CPU-visible VRAM within a small per-process budget; NULL when it does not fit (take rn_vk_buffer_create)
rn_vk_buffer *rn_vk_buffer_create_in(rn_vk *vk, rn_vk_buffer *parent, size_t offset, size_t bytes);   // bytes of parent's memory (a heap's buffer); NULL if offset is misaligned
void *rn_vk_buffer_contents(rn_vk_buffer *b);
uint64_t rn_vk_buffer_address(rn_vk *vk, rn_vk_buffer *b);       // the buffer's 64-bit GPU address; 0 without VK_KHR_buffer_device_address
int rn_vk_has_buffer_addresses(rn_vk *vk);
// A buffer in VRAM the CPU cannot map (Metal Private): contents is NULL, the memory starts zeroed. NULL when VRAM refuses it (the caller then takes host memory).
rn_vk_buffer *rn_vk_buffer_create_device(rn_vk *vk, size_t bytes);
int rn_vk_buffer_is_device(const rn_vk_buffer *b);
uint64_t rn_vk_device_bytes(void);                   // device-local bytes this process holds
uint64_t rn_vk_vram_size(rn_vk *vk);                  // the device-local heap's size (0 if not known)
uint64_t rn_vk_max_storage_range(rn_vk *vk);          // maxStorageBufferRange
void rn_vk_memory_describe(rn_vk *vk, char *out, size_t n);   // the memory heaps and types, for the log
// On the card, in order with the work recorded before (inside an open batch), else submitted and waited for; 0 on success. fill: offset and size multiples of 4 (else 4).
int rn_vk_buffer_copy(rn_vk *vk, rn_vk_buffer *src, uint64_t soff, rn_vk_buffer *dst, uint64_t doff, uint64_t size);
int rn_vk_buffer_fill(rn_vk *vk, rn_vk_buffer *dst, uint64_t off, uint64_t size, uint32_t value);
size_t rn_vk_buffer_length(const rn_vk_buffer *b);
void rn_vk_buffer_destroy(rn_vk *vk, rn_vk_buffer *b);

// Images. A 2D, single-level image in RADV memory with a host copy ("staging") next to it, kept in step at the borders of a dispatch: what the host wrote (rn_vk_image_host_wrote)
// is copied in before the dispatch that uses the image, and an image bound as a storage image is copied back after it, so the host copy is current once the dispatch has returned.
// This is the first version of Metal textures (docs/M6_METAL_ON_RADV.md): an IOSurface or any host memory cannot be imported by RADV yet (the kext has no userptr).
typedef struct rn_vk_image rn_vk_image;
typedef struct rn_vk_sampler rn_vk_sampler;
enum { RN_VK_RGBA8 = 1, RN_VK_BGRA8, RN_VK_R8, RN_VK_RG8, RN_VK_R16F, RN_VK_RGBA16F, RN_VK_R32F, RN_VK_RG32F, RN_VK_RGBA32F, RN_VK_R32U, RN_VK_R32I, RN_VK_RGBA8U, RN_VK_RGBA8_SRGB, RN_VK_BGRA8_SRGB, RN_VK_RGB10A2, RN_VK_BGR10A2, RN_VK_RG16F, RN_VK_R16, RN_VK_RG16, RN_VK_RGBA16, RN_VK_A8, RN_VK_D16, RN_VK_D32, RN_VK_D32S8, RN_VK_RG16U };   // D16, D32 and D32S8 are depth formats: rn_vk_depth only, never an rn_vk_image
unsigned rn_vk_format_texel_bytes(int format);                      // 0: unknown format
rn_vk_image *rn_vk_image_create(rn_vk *vk, int format, uint32_t width, uint32_t height);   // NULL: format not supported by the card or no memory
rn_vk_image *rn_vk_image_create3d(rn_vk *vk, int format, uint32_t width, uint32_t height, uint32_t depth);   // depth > 1: a 3D image (sampled only); staging is depth slices of width * height texels
rn_vk_image *rn_vk_image_create_layers(rn_vk *vk, int format, uint32_t width, uint32_t height, uint32_t depth, int array);   // array: depth is the layer count of a 2D array (sampled only), staged like a 3D image
rn_vk_image *rn_vk_image_create_mips(rn_vk *vk, int format, uint32_t width, uint32_t height, uint32_t depth, int array, uint32_t levels);   // levels is clamped to the full chain (1 when the format cannot be blitted); the host copy holds level after level
uint32_t rn_vk_image_levels(rn_vk_image *img);
size_t rn_vk_image_level_offset(rn_vk_image *img, uint32_t level);    // where a level starts in the host copy (rn_vk_image_staging); its rows are width >> level texels
int rn_vk_image_gen_mips(rn_vk *vk, rn_vk_image *img);               // generateMipmaps: every level from level 0, on the card (0 on success)
rn_vk_image *rn_vk_image_from_host(rn_vk *vk, int format, uint32_t width, uint32_t height, void *ptr, size_t pitch, size_t bytes);   // linear image over page-aligned host memory (an IOSurface's), zero copy; NULL: keep copying
int rn_vk_image_is_host(rn_vk_image *img);                          // 1: made by rn_vk_image_from_host, no host copy exists, rn_vk_image_staging is the memory itself
void *rn_vk_image_staging(rn_vk_image *img);                        // width * height texels, rows rn_vk_image_row_bytes apart
size_t rn_vk_image_row_bytes(rn_vk_image *img);                     // width * texel bytes, except for a zero-copy image over an IOSurface: the surface's row pitch
void rn_vk_image_host_wrote(rn_vk_image *img);
// A view with another format of the same texel size (RN_VK_* as in rn_vk_image_create), components swizzled by VkComponentSwizzle values (NULL: as they are). It shares the image, its
// memory and its host copy with `base`, which must outlive it; destroy it with rn_vk_image_destroy. NULL: sizes differ or the card cannot sample that format.
rn_vk_image *rn_vk_image_view(rn_vk *vk, rn_vk_image *base, int format, const unsigned swizzle[4]);
rn_vk_image *rn_vk_image_view_levels(rn_vk *vk, rn_vk_image *base, int format, const unsigned swizzle[4], uint32_t first, uint32_t count);   // levels first .. first + count - 1; NULL outside the image
int rn_vk_image_set_swizzle(rn_vk *vk, rn_vk_image *im, const unsigned swizzle[4]);   // a descriptor swizzle: sampling only, attachments keep the identity
void rn_vk_image_destroy(rn_vk *vk, rn_vk_image *img);
// Multisampling. rn_vk_sample_counts: the sample counts (VkSampleCountFlags: 1, 2, 4, 8 ...) a multisample image can have here (rendered into with colour and depth, and sampled).
// A multisample image is a 2D render target and sampled texture (texture2d_ms) that the host never reads or writes: it starts at zero and reaches a plain image only through a resolve (rn_vk_target).
uint32_t rn_vk_sample_counts(const rn_vk *vk);
rn_vk_image *rn_vk_image_create_ms(rn_vk *vk, int format, uint32_t width, uint32_t height, uint32_t samples);   // NULL: count or format not supported (rn_vk_image_last_error)
int rn_vk_image_rnfmt(const rn_vk_image *img);                     // the RN_VK_ format of an image (0: none), to make a render pipeline for the format a pass really draws into
uint32_t rn_vk_image_samples(rn_vk_image *img);                    // 1 for a plain image

// Sampler state as the translator reports it for a sampler written in the shader (RedNaviMTL/rn_air.h) and as MTLSamplerDescriptor has it.
typedef struct {
    uint32_t min_filter, mag_filter;     // 0 nearest, 1 linear
    uint32_t mip_filter;                 // 0 none, 1 nearest, 2 linear
    uint32_t address[3];                 // 0 clamp to zero, 1 clamp to edge, 2 repeat, 3 mirrored repeat, 4 clamp to border
    uint32_t pixel_coords;               // 1: unnormalized coordinates
    uint32_t border;                     // 0 transparent black, 1 opaque black, 2 opaque white
    float lod_min, lod_max;
} rn_vk_sampler_desc;
rn_vk_sampler *rn_vk_sampler_create(rn_vk *vk, const rn_vk_sampler_desc *d);
void rn_vk_sampler_destroy(rn_vk *vk, rn_vk_sampler *s);

// A compute pipeline from SPIR-V (entry point "main"): descriptors at set 0 with the binding numbers and kinds given (at most RN_VK_MAX_BINDINGS) and push_bytes of push constants.
// The resources of a dispatch are passed in the order the bindings were given here. With specialize_local_size the module's local size is the specialization constants 0, 1 and 2 (what
// the AIR translator emits) and a pipeline is built for each local size that is dispatched; without it the module's own local size is used. specialize_local_size 2: the
// translator's threads-dynamic kernels, which also take 48 bytes of push constants (push_bytes) per dispatch region and are run with rn_vk_dispatch_threads.
#define RN_VK_MAX_BINDINGS 64
enum { RN_VK_BUFFER = 0, RN_VK_SAMPLED_IMAGE = 1, RN_VK_STORAGE_IMAGE = 2, RN_VK_SAMPLER = 3, RN_VK_STATIC_SAMPLER = 4, RN_VK_INPUT_ATTACHMENT = 6, RN_VK_UNIFORM_BUFFER = 10 };    // the numbers of rn_air.h
// sampler: for RN_VK_STATIC_SAMPLER. element, count: one descriptor of an array binding (array<texture2d<float>, count> of the shader), element in 0 ... count - 1; the entries of
// one array share `binding`, and the layout gets the binding once with count descriptors. count 0 or 1: a plain binding.
typedef struct { uint32_t binding; uint32_t writable; uint32_t kind; const rn_vk_sampler_desc *sampler; uint32_t element, count; } rn_vk_binding;
// The global set 2 of sampled images and samplers that argument buffers index (a handle is a slot; 0 is the null handle). The slot of an image or a sampler is made the first time it is asked for
// and lives as long as the object; 0 means the device cannot do it. rn_vk_bindless_use_image names an image the next dispatch of this thread reaches through an argument buffer, so that it is current
// on the card.
uint32_t rn_vk_bindless_image_slot(rn_vk *vk, rn_vk_image *im);
uint32_t rn_vk_bindless_sampler_slot(rn_vk *vk, rn_vk_sampler *s);
void rn_vk_bindless_use_image(rn_vk_image *im);
rn_vk_compute *rn_vk_compute_create(rn_vk *vk, const uint32_t *spirv, size_t bytes, unsigned nbind, const rn_vk_binding *binds, unsigned push_bytes, int specialize_local_size);
void rn_vk_compute_destroy(rn_vk *vk, rn_vk_compute *c);
unsigned rn_vk_compute_binding_count(const rn_vk_compute *c);

// What one binding gets in a dispatch: buffer (and the byte offset, covering the buffer from there to its end) for a buffer, image for either image kind, sampler for RN_VK_SAMPLER.
// Static samplers take nothing.
typedef struct { rn_vk_buffer *buffer; uint64_t offset; rn_vk_image *image; rn_vk_sampler *sampler; } rn_vk_arg;

// Records one dispatch, submits it to the compute queue and waits for it (0 on success). The first synchronous version: a command buffer of the Metal side will batch these.
// groups: threadgroups per grid; local: threads per threadgroup (used with specialize_local_size, else ignored; NULL: 1,1,1). Vulkan wants a buffer offset to be a multiple of
// rn_vk_storage_offset_alignment(); a binding that is not is refused (return 4). Return 6: a resource is missing or of the wrong kind.
int rn_vk_dispatch(rn_vk *vk, rn_vk_compute *c, const rn_vk_arg *args, const void *push, const uint32_t groups[3], const uint32_t local[3]);
// For specialize_local_size 2: a grid of `threads` threads in threadgroups of `tpt`, any size (the edges get smaller threadgroups, as with Metal's dispatchThreads:).
// Returns what rn_vk_dispatch returns.
int rn_vk_dispatch_threads(rn_vk *vk, rn_vk_compute *c, const rn_vk_arg *args, const uint32_t threads[3], const uint32_t tpt[3]);
uint64_t rn_vk_storage_offset_alignment(const rn_vk *vk);

// Render pipelines and render passes (docs/M6_METAL_ON_RADV.md). The vertex module is in descriptor set 0 and the fragment module in set 1 (RedNaviMTL/rn_air.h); the vertex input is
// empty unless the desc gives attributes (shaders may also read vertices from buffers with the vertex index), no culling, no depth, blending as the desc says, one sample. The viewport is flipped to Metal's y-up clip space: the
// translated vertex shaders write Position as Metal has it and Vulkan's clip space is y-down, so the viewport gets a negative height.
typedef struct rn_vk_render rn_vk_render;
// Blend state in Vulkan's numbers (VkBlendFactor, VkBlendOp), a vertex attribute (format is a VkFormat) and a vertex buffer binding (stride 0 is not supported).
typedef struct { int enabled; unsigned src_rgb, dst_rgb, op_rgb, src_a, dst_a, op_a, write_mask; } rn_vk_blend;
typedef struct { unsigned location, binding, format, offset; } rn_vk_vattr;
typedef struct { unsigned binding, stride, per_instance; } rn_vk_vlayout;
typedef struct { rn_vk_buffer *buffer; uint64_t offset; } rn_vk_vbuf;
typedef struct {
    const uint32_t *vs; size_t vs_bytes;
    const uint32_t *fs; size_t fs_bytes;
    unsigned nvbind; const rn_vk_binding *vbinds;      // vertex module resources (set 0)
    unsigned nfbind; const rn_vk_binding *fbinds;      // fragment module resources (set 1)
    unsigned ntargets; int target_formats[8];          // RN_VK_* of each colour attachment
    unsigned topology;                                 // 0 points, 1 lines, 2 line strip, 3 triangles, 4 triangle strip
    unsigned cull_mode;                                // VkCullModeFlags: 0 none, 1 front, 2 back
    int front_clockwise;                               // front-facing triangles wind clockwise on the screen (Metal's default)
    rn_vk_blend blend[8];                              // per colour attachment; write_mask is Vulkan's (R 1, G 2, B 4, A 8): 15 writes all
    unsigned nvattr; const rn_vk_vattr *vattrs;        // vertex input of [[stage_in]] functions, locations as the shader declares them
    unsigned nvlayout; const rn_vk_vlayout *vlayouts;
    int depth_format;                                  // RN_VK_D16, D32 or D32S8 when the pass has a depth (and stencil) attachment, else 0; needs VK_EXT_extended_dynamic_state (else ignored)
    unsigned samples;                                  // samples of the pass's attachments (Metal's rasterSampleCount); 0 or 1: plain images. A multisample pipeline cannot use framebuffer fetch
} rn_vk_render_desc;
rn_vk_render *rn_vk_render_create(rn_vk *vk, const rn_vk_render_desc *d);   // NULL: RADV refused it
void rn_vk_render_destroy(rn_vk *vk, rn_vk_render *r);

// The depth (and stencil) attachment of a pass: an image of the card only, with no host copy. Its contents are never read back; a texture of a depth format cannot be sampled or filled by the host.
typedef struct rn_vk_depth rn_vk_depth;
rn_vk_depth *rn_vk_depth_create(rn_vk *vk, int format, uint32_t width, uint32_t height);   // NULL: the card has no such depth format or no memory
rn_vk_depth *rn_vk_depth_create_ms(rn_vk *vk, int format, uint32_t width, uint32_t height, uint32_t samples);   // the depth attachment of a multisample pass (samples as its colour targets)
void rn_vk_depth_destroy(rn_vk *vk, rn_vk_depth *d);                                       // waits for the work that uses it
int rn_vk_depth_format_has_stencil(int format);
typedef struct { rn_vk_depth *depth; int clear_depth; float depth_value; int clear_stencil; uint32_t stencil_value; } rn_vk_depth_target;
// Depth and stencil state of a draw, in Vulkan's numbers (VkCompareOp, VkStencilOp: Metal's MTLCompareFunction and MTLStencilOperation have the same values). All zero: no depth test, no depth
// write, no stencil test (what Metal does when no depth stencil state is set).
typedef struct { unsigned fail, pass, depth_fail, cmp; uint32_t read_mask, write_mask, ref; } rn_vk_stencil_face;
typedef struct { int depth_test, depth_write; unsigned depth_cmp; int stencil_test; rn_vk_stencil_face front, back; } rn_vk_ds;
typedef struct { rn_vk_image *image; int clear; float color[4]; int discard; rn_vk_image *resolve; uint32_t area_w, area_h; } rn_vk_target;   // clear: 1 clears to color first, else the contents are loaded; discard: the host copy is not updated afterwards (store action don't care); resolve: a plain image the multisample image is resolved into after the pass (NULL: none); area_w/area_h: the render area from the top left corner (MTLRenderPassDescriptor.renderTargetWidth/Height; 0: the whole image), which the clear and the draws stay inside
typedef struct {
    rn_vk_render *pipe;
    const rn_vk_arg *vargs, *fargs;                    // one per binding of the vertex and fragment module
    int has_viewport; double viewport[6];              // x, y, width, height, znear, zfar (Metal's); default: the whole target
    int has_scissor; uint32_t scissor[4];              // x, y, width, height; default: the whole target
    uint32_t first_vertex, vertex_count, instance_count, first_instance;
    const rn_vk_vbuf *vbufs;                           // 31 entries, by vertex buffer binding (used for the bindings the pipeline declares)
    int has_blend_color; float blend_color[4];
    rn_vk_ds ds;                                       // used when the pipeline and the pass have a depth attachment
    rn_vk_buffer *index_buffer; uint64_t index_offset; int index32; int32_t base_vertex;   // indexed draw: vertex_count is the index count
} rn_vk_draw;
// One render pass over the targets with the draws in order (no draws: only the clears are done), submitted and waited for (0 on success; 5 pipeline not usable with these targets, 6 a resource is missing, 4 a buffer
// offset is wrong). The targets' host copies are current afterwards.
void rn_vk_latency_probe(rn_vk *vk, unsigned n, double *min_us, double *avg_us, double *max_us);   // submit + wait of an empty command buffer, in microseconds
void rn_vk_bandwidth_probe(rn_vk *vk, int format, unsigned n, double *up_ms, double *down_ms);   // 1080p BGRA copy host to card and back, ms each
void *rn_vk_symbol(rn_vk *vk, const char *name);   // dlsym in the Vulkan driver library
void rn_vk_batch_begin(rn_vk *vk);      // render passes are recorded and submitted together at rn_vk_batch_end (0, or the failure of the submit); calls that need the card's results submit earlier
int rn_vk_batch_end(rn_vk *vk);
void rn_vk_batch_lock(void);          // the (recursive) lock a batch is recorded and run under, for work that has to be ordered against it without opening a batch
void rn_vk_batch_unlock(void);
// Debug aid for a pass capture: while rn_vk_snap_on is set, a render pass into a window-sized BGRA8 target copies the target after some of its draws (the first six, every 16th, the last) and
// hands the pixels to rn_vk_snap_hook once the batch has run. It shows which draw of a pass changes a given region.
extern int rn_vk_snap_on, rn_vk_snap_small; extern unsigned rn_vk_snap_seq;
extern void (*rn_vk_snap_hook)(unsigned seq, unsigned draw, uint32_t w, uint32_t h, const uint8_t *bgra);
int rn_vk_image_hist(rn_vk_image *img, const uint8_t **rec, const uint8_t **sub, const uint8_t **aft);   // aft: the card's copy right after the upload, or NULL
int rn_vk_image_verify(rn_vk *vk, rn_vk_image *im, size_t *ndiff, size_t *first, uint8_t **host, uint8_t **card);   // pass-capture aid: the image read back from the card against its host copy (0 = compared)
void rn_vk_host_lock(void);             // experiment: serialise a host write to an image's host copy with the batches (marker /Users/Shared/rednavi-hostlock); unlock after rn_vk_image_host_wrote
void rn_vk_host_unlock(void);
void rn_vk_batch_sync(rn_vk *vk);       // submits what is recorded and waits for it (a host access to a buffer a recorded pass reads or writes calls this first)
void rn_vk_batch_bytes_begin(rn_vk *vk);   // before the bindings of a batched dispatch
int rn_vk_batch_bytes(rn_vk *vk, const void *data, size_t len, rn_vk_buffer **buf, uint64_t *off);   // constant data in reused space; nonzero: make a buffer
int rn_vk_image_buffer_copy(rn_vk *vk, rn_vk_image *im, rn_vk_buffer *buf, uint64_t off, size_t bpr, int to_image);   // a texture over a buffer, synchronised on the card in the open batch; nonzero: take the host path
int rn_vk_image_skip_upload(rn_vk *vk, rn_vk_image *img, rn_vk_buffer *buf, uint64_t off, size_t bpr);   // a new texture over a buffer: 0 when the card fills it before every use and nothing is uploaded now
// Copies recorded into the open batch; nonzero: not recorded, the caller syncs (rn_vk_batch_sync) and does it the old way.
extern __thread const char *rn_vk_prof_name;       // the kernel of the next dispatch (profile)
void rn_vk_prof_dump(void (*line)(const char *));
int rn_vk_batch_image_buffer(rn_vk *vk, rn_vk_image *im, rn_vk_buffer *buf, uint64_t off, size_t bpr, uint32_t x, uint32_t y, uint32_t w, uint32_t h, int to_image);
int rn_vk_batch_host_copy(rn_vk *vk, rn_vk_image *im, rn_vk_buffer *buf, uint64_t off, size_t bpr, uint32_t x, uint32_t y, uint32_t w, uint32_t h, int to_image);   // as rn_vk_batch_image_buffer, also without dispatch batching
int rn_vk_batch_buffer_copy(rn_vk *vk, rn_vk_buffer *src, uint64_t soff, rn_vk_buffer *dst, uint64_t doff, uint64_t size);
int rn_vk_batch_buffer_fill(rn_vk *vk, rn_vk_buffer *dst, uint64_t off, uint64_t size, uint32_t value);
int rn_vk_batch_image_region(rn_vk *vk, rn_vk_image *src, rn_vk_image *dst, uint32_t sx, uint32_t sy, uint32_t dx, uint32_t dy, uint32_t w, uint32_t h);
int rn_vk_batch_copy(rn_vk *vk, rn_vk_image *src, rn_vk_image *dst);   // rn_vk_image_copy at the end of the open batch (the same submit)
int rn_vk_batch_copy_open(rn_vk *vk, rn_vk_image *src, rn_vk_image *dst);   // the same, beginning the batch if nothing is recorded yet
int rn_vk_image_copy(rn_vk *vk, rn_vk_image *src, rn_vk_image *dst);   // whole image to an image of the same size and format on the card, waited for
int rn_vk_image_copy_region(rn_vk *vk, rn_vk_image *src, rn_vk_image *dst, uint32_t sx, uint32_t sy, uint32_t dx, uint32_t dy, uint32_t w, uint32_t h);   // a rectangle between two images of the same format on the card
int rn_vk_render_pass(rn_vk *vk, const rn_vk_target *targets, unsigned ntargets, const rn_vk_draw *draws, unsigned ndraws);
int rn_vk_render_pass_ds(rn_vk *vk, const rn_vk_target *targets, unsigned ntargets, const rn_vk_depth_target *depth, const rn_vk_draw *draws, unsigned ndraws);   // depth: NULL for none

// The test of tools/mtl_init_harness: the compute shader of mesa-bridge/test/vk_dispatch.comp (v[i] = i * 3 + 7, 64 invocations per group). Prints to stderr, returns 0 when every value is right.
// Video decode (RedNaviVideo, after darrenintr's port). The shared device here has no video queue, so rn_vk_get_video_device_info answers 0 and the VideoToolbox
// bridge opens a decode device of its own on the same RADV.
typedef struct {
    void *instance;                 // VkInstance
    void *physical_device;          // VkPhysicalDevice
    void *device;                   // VkDevice
    void *gipa;                     // PFN_vkGetInstanceProcAddr
    int   tx_queue_family;          // compute and transfer family for the video transfers
    int   decode_queue_family;      // VK_QUEUE_VIDEO_DECODE_BIT_KHR family (-1 if none)
    uint32_t video_codec_ops;       // VkVideoCodecOperationFlagsKHR
    const char *const *enabled_dev_extensions;
    uint32_t enabled_dev_extension_count;
    const void *device_features2;   // const VkPhysicalDeviceFeatures2 *
} rn_vk_video_device_info;
int rn_vk_get_video_device_info(const rn_vk *vk, rn_vk_video_device_info *out);
int rn_vk_video_client_allowed(void);             // not WindowServer, and RN_VIDEO_DISABLE unset
uint32_t rn_vk_video_codec_ops(const rn_vk *vk);  // the decode codec operations of the GPU's video decode queue family (0: none)
typedef void (*rn_vk_hang_reporter)(void *ctx, const char *path, uint64_t serial, int wait_result, int recovered);
void rn_vk_set_hang_reporter(rn_vk_hang_reporter reporter, void *ctx);
int rn_vk_supports_ordered_fetch(const rn_vk *vk);
void rn_vk_vulkan_handles(const rn_vk *vk, void **inst, void **pd, void **gipa);
int rn_vk_selftest(const char *dir);

#ifdef __cplusplus
}
#endif
