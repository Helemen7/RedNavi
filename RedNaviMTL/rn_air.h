// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors

// The interface between the plug-in (BSD-3-Clause) and the AIR to SPIR-V translator. The translator is NOT part of this code base: it is a separate shared library,
// librn_air2spirv.dylib, looked for next to RADV (rn_vk_dir()), so that a translator under another licence (the candidate, metal2vulkan, is LGPL-3.0-or-later) stays a separate work
// that is dynamically loaded and can be replaced by the user. Nothing here includes or copies translator code. When the library is absent every pipeline from a Metal library fails
// with an error that says so.
//
// int rn_air_translate(const void *bitcode, size_t bytes, const char *entry, rn_air_kernel_info *info, uint32_t **spirv, size_t *spirv_bytes, char *err, size_t errlen);
//   bitcode: the LLVM bitcode of one function of a metallib (RedNaviMTL/metallib.h); entry: its name. Returns 0 on success and a SPIR-V module (entry point "main", validated)
//   in *spirv, to be released with rn_air_free(*spirv, *spirv_bytes); non-zero with a one-line reason in err otherwise.
//
// The module has descriptors at set 0: storage buffers, one per Metal buffer the kernel uses (info.bindings: Metal index, binding number, writable), including the ones the app fills with
// -setBytes:length:atIndex: (a constant argument is a read-only buffer too), and the threadgroup size as specialization constants info.local_size_spec_ids (0, 1, 2). The grid is
// in push constants (info.dispatch_push_bytes at offset 0): the app's grid is split into regions of whole threadgroups and one smaller threadgroup per edge (rn_vk_dispatch_threads). Textures (sampled or storage images) and samplers set by the app are listed in the same array with their kind;
// the Metal index spaces of buffers, textures and samplers are separate. A storage image has no format in the module (it is read and written without one). Multisampled textures and other resources are refused with an error, for now.
//
// The tools the translator runs: llvm-dis (bitcode to LLVM IR) and spirv-val. rn_air_translate points METAL2VULKAN_LLVM_DIS and METAL2VULKAN_SPIRV_VAL at copies in the
// library's directory when there are some, and otherwise leaves the environment and PATH alone.
#pragma once
#include <stddef.h>
#include <stdint.h>
// The layout of the argument buffer at [[buffer(buffer_index)]] of the kernel or function entry (bitcode or text), read from its AIR metadata (rn_mtl3_argbuf.inc). kind: 0 buffer, 1
// constant bytes, 2 texture, 3 sampler, 255 not encoded. Needs a translator library with rn_air_argument_layout (else returns 1).
#define RN_AIR_ARG_MAX_FIELDS 64
typedef struct { uint32_t id, offset, size, kind, count; char type_name[32]; } rn_air_arg_field;
typedef struct { uint32_t length, align, nfields; rn_air_arg_field fields[RN_AIR_ARG_MAX_FIELDS]; } rn_air_arg_layout;
int rn_air_argument_layout(const char *dir, const void *bitcode, size_t bytes, const char *entry, uint32_t buffer_index, rn_air_arg_layout *out, char *err, size_t errlen);

#ifdef __cplusplus
extern "C" {
#endif

#define RN_AIR_MAX_BINDINGS 64

typedef struct {
    uint32_t metal_index;      // [[buffer(n)]]
    uint32_t binding;          // the descriptor binding in set 0
    uint32_t writable;         // 0: the kernel only reads it
    uint32_t kind;             // RN_AIR_BUFFER, RN_AIR_TEXTURE (sampled), RN_AIR_STORAGE_IMAGE or RN_AIR_SAMPLER; metal_index is [[texture(n)]] or [[sampler(n)]] for the last three
    uint32_t dim;              // textures: 0 1D, 1 2D, 2 3D, 3 cube, 4 buffer; +8 when arrayed; +16 (RN_AIR_DIM_MS) when multisampled (texture2d_ms, depth2d_ms)
    // RN_AIR_STATIC_SAMPLER only (a constexpr sampler of the shader; the app does not set it): filters 0 nearest, 1 linear; mip filter 0 none, 1 nearest, 2 linear;
    // address modes 0 clamp to zero, 1 clamp to edge, 2 repeat, 3 mirrored repeat, 4 clamp to border; pixel_coords 1: unnormalized coordinates; border 0 transparent black,
    // 1 opaque black, 2 opaque white.
    uint32_t min_filter, mag_filter, mip_filter, address[3], pixel_coords, border;
    float lod_min, lod_max;
    // An array of textures (array<texture2d<float>, N> at [[texture(n)]]): one entry per element, metal_index n + array_element, all with the same binding, which holds
    // array_count descriptors. 0 and 0 for the rest. A translator library from before these fields has a shorter struct and refuses such shaders.
    uint32_t array_element, array_count;
} rn_air_binding;
#define RN_AIR_DIM_MS 16
#define RN_AIR_DIM_ADDRESS_TABLE 0x100   // a buffer binding (kind RN_AIR_BUFFER, metal_index 0xFFFF) with this dim is the table of GPU addresses of the kernel's buffers: 64-bit entry n is the address of the buffer at Metal index n (plus its offset), 32 + n the same for a buffer the kernel sees as array_ref; the plug-in fills it at each dispatch
enum { RN_AIR_BUFFER = 0, RN_AIR_TEXTURE = 1, RN_AIR_STORAGE_IMAGE = 2, RN_AIR_SAMPLER = 3, RN_AIR_STATIC_SAMPLER = 4, RN_AIR_NULL_TEXTURE = 5, RN_AIR_COLOR_INPUT = 6, RN_AIR_UNIFORM_BUFFER = 10 };   // 5: a texture the translator adds where the real one is absent in this variant: the plug-in binds a 1 x 1 texture; 6: a [[color(n)]] framebuffer-fetch input (metal_index n): an input attachment of the fragment stage, descriptor set 3, the plug-in binds render target n; 10: constant/uniform buffer emitted by ABI v2/v3 translators

typedef struct {
    uint32_t binding_count;
    rn_air_binding bindings[RN_AIR_MAX_BINDINGS];
    uint32_t local_size[3];            // default threads per threadgroup of the module
    uint32_t local_size_spec_ids[3];   // specialization constant ids of the three dimensions
    uint32_t dispatch_push_bytes;      // push constants (at offset 0) each dispatch must write: 48 = thread grid, thread base, threadgroup base, threadgroup grid (4 x uint32[3])
    // vertex and fragment stages
    uint32_t set;                      // the descriptor set of the module: vertex 0, fragment 1 (the two stages of a pipeline share one namespace of binding numbers)
    uint32_t render_target_count;      // fragment: the colour attachments it writes (locations)
    uint32_t render_target_locations[8];
    uint32_t uses_vertex_index, uses_instance_index;   // vertex
} rn_air_kernel_info;
enum { RN_AIR_KERNEL = 0, RN_AIR_VERTEX = 1, RN_AIR_FRAGMENT = 2 };

// 0 on success. dir: where to look for librn_air2spirv.dylib (NULL: rn_vk_dir()).
int rn_air_translate(const char *dir, const void *bitcode, size_t bytes, const char *entry, rn_air_kernel_info *info, uint32_t **spirv, size_t *spirv_bytes, char *err, size_t errlen);
// The same for a vertex or fragment function (stage: RN_AIR_*). Vertex functions that read their input with [[stage_in]] attributes are refused for now; the varyings of a vertex
// and a fragment function that are translated apart meet by their Location numbers, which the translator derives from the names. A vertex module is in descriptor set 0, a fragment
// module in set 1 (info.set), with the same per-binding ABI as kernels; neither has the dispatch push constants.
int rn_air_translate_stage(const char *dir, int stage, const void *bitcode, size_t bytes, const char *entry, rn_air_kernel_info *info, uint32_t **spirv, size_t *spirv_bytes, char *err, size_t errlen);
// A function constant value (newFunctionWithName:constantValues:error:): index is the constant's index, or negative when it is given by name; size bytes at data are the value in
// Metal's layout for its data type (bool 1 byte, int and float 4, vectors the components one after the other).
typedef struct { int32_t index; const char *name; uint32_t size; const void *data; } rn_air_const;
// rn_air_translate_stage for a function specialized with constants: the module is specialized before it is translated, so what a constant switches off is not in the bindings. A
// translator library without rn_air_translate_stage_fc fails here when nconsts is not 0.
int rn_air_translate_stage_fc(const char *dir, int stage, const void *bitcode, size_t bytes, const char *entry, const rn_air_const *consts, unsigned nconsts, rn_air_kernel_info *info, uint32_t **spirv, size_t *spirv_bytes, char *err, size_t errlen);
// The byte length the app set for threadgroup buffer `index` (-setThreadgroupMemoryLength:atIndex:). A threadgroup buffer the translator is not told about gets its default of
// 2048 bytes; each listed one is built into the module at its length, so a different length is a different module (rn_air_translate_stage_tg).
typedef struct { uint32_t index; uint32_t bytes; } rn_air_tg_length;
int rn_air_translate_stage_tg(const char *dir, int stage, const void *bitcode, size_t bytes, const char *entry, const rn_air_const *consts, unsigned nconsts, const rn_air_tg_length *tgs, unsigned ntgs, rn_air_kernel_info *info, uint32_t **spirv, size_t *spirv_bytes, char *err, size_t errlen);
#define RN_AIR_VK_ORDERED_COLOR (1u << 0)
typedef struct {
    uint32_t pixel_format;
    uint32_t blending_enabled;
    uint32_t write_mask;
    uint32_t src_rgb, dst_rgb, src_a, dst_a;
    uint32_t op_rgb, op_a;
} rn_air_attachment;
typedef struct {
    const rn_air_attachment *attachments;
    uint32_t nattachments;
    uint32_t depth_or_stencil;
    uint32_t alpha_to_coverage;
    uint32_t raster_sample_count;
    uint32_t rasterization_enabled;
    uint32_t max_call_stack_depth;
    uint32_t texture_write_rounding;
} rn_air_render_state;
void rn_air_bind_vk_device(void *vk_instance, void *vk_physical_device, void *vk_get_instance_proc_addr, uint32_t features);
int rn_air_has_render_state(const char *dir);
int rn_air_ordered_fetch_active(void);
int rn_air_translate_stage_rp(const char *dir, int stage, const void *bitcode, size_t bytes, const char *entry, const rn_air_const *consts, unsigned nconsts, const rn_air_tg_length *tgs, unsigned ntgs, const rn_air_render_state *rs, rn_air_kernel_info *info, uint32_t **spirv, size_t *spirv_bytes, char *err, size_t errlen);
void rn_air_free(uint32_t *spirv, size_t bytes);

// Function stitching (newLibraryWithStitchedDescriptor:, which CoreImage compiles its filter graphs with). One graph of calls to stitchable functions becomes the LLVM text of one compute kernel
// named `kernel`; pass that text (it is not bitcode) to rn_air_translate_stage_fc in place of bitcode, with the kernel's name as the entry. fns are the stitchable functions with their LLVM
// bitcode (the functions of the metallib that hold them). Arguments: kind 0 the result of node a; 1 buffer address: buffer a plus byte offset b, c != 0 passes the value stored there instead
// of the address; 2 buffer a; 3 texture a; 4 sampler a; 5 thread_position_in_grid; 6 thread_position_in_threadgroup (7 threadgroup, 8 imageblock and 9 graph arguments are refused).
// A node with no name is an early return: the kernel returns when node `condition` is true. `deps` are nodes that run first. Returns 0 and a text released with rn_air_stitch_free(), or a
// reason in err. A translator library without rn_air_stitch fails here.
typedef struct { const char *name; const void *bitcode; size_t bytes; } rn_air_stitch_fn;
typedef struct { uint32_t kind; uint32_t a; uint64_t b; uint32_t c; } rn_air_stitch_arg;
typedef struct { const char *name; uint32_t condition; const rn_air_stitch_arg *args; uint32_t nargs; const uint32_t *deps; uint32_t ndeps; } rn_air_stitch_node;
// 1 when the translator takes the raster sample count of the pipeline a fragment function is translated for (air.get_num_samples) in bits 8 and up of the stage
// argument: stage RN_AIR_FRAGMENT | samples << 8. Without them, or with an older translator, a fragment function is translated for one sample.
int rn_air_raster_samples_supported(void);
int rn_air_stitch(const char *dir, const char *kernel, const rn_air_stitch_fn *fns, unsigned nfns, const rn_air_stitch_node *nodes, unsigned nnodes, char **text, size_t *text_bytes, char *err, size_t errlen);
void rn_air_stitch_free(char *text);

// DAG functions (newLibraryWithDAG:functions:error:, MetalPerformanceShaders). One graph becomes the LLVM text of one visible function named `function`: nodes as for rn_air_stitch, with
// argument kind 9 for the function's argument a; a node's name is the name of one of fns (as the DAG calls it), whose symbol in its bitcode is `symbol` and whose function constants are
// built in first. `output` is the node whose value the function returns, or negative for none. Text released with rn_air_stitch_free().
typedef struct { const char *name; const char *symbol; const void *bitcode; size_t bytes; const rn_air_const *consts; uint32_t nconsts; } rn_air_dag_fn;
int rn_air_stitch_function(const char *dir, const char *function, const rn_air_dag_fn *fns, unsigned nfns, const rn_air_stitch_node *nodes, unsigned nnodes, int output, char **text, size_t *text_bytes, char *err, size_t errlen);
// The kernel (bitcode or text) with the visible functions fns (name, LLVM text) linked in where it calls them; a function it calls that is not given returns zero. Pass the text to
// rn_air_translate_stage_fc in place of the kernel's bitcode. Text released with rn_air_stitch_free().
int rn_air_link_visible(const char *dir, const void *kernel, size_t bytes, const rn_air_stitch_fn *fns, unsigned nfns, char **text, size_t *text_bytes, char *err, size_t errlen);
// rn_air_link_visible for a pipeline whose kernel may read visible function tables (-setVisibleFunctionTable:atBufferIndex:). fns are the pipeline's linked functions in order: the
// function at position k has the handle word k + 1 (0 is the null function). A kernel that reads a table gets its table parameter turned into a buffer of 64-bit handle words, one per
// slot, and each lookup dispatches on the word it reads, so the table can be filled after the pipeline exists. A kernel without a table is linked as rn_air_link_visible does. A
// translator library without rn_air_link_runtime links with rn_air_link_visible, which has no tables. Text released with rn_air_stitch_free().
int rn_air_link_runtime(const char *dir, const void *kernel, size_t bytes, const rn_air_stitch_fn *fns, unsigned nfns, char **text, size_t *text_bytes, char *err, size_t errlen);

// Bitmask of optional Metal 3 shader lowering entry points exported by the translator.
#define RN_AIR_CAP_TILE_PIPELINES            (1u << 0)
#define RN_AIR_CAP_TESS_PIPELINES            (1u << 1)
#define RN_AIR_CAP_MESH_PIPELINES            (1u << 2)
#define RN_AIR_CAP_FUNCTION_POINTERS         (1u << 3)
#define RN_AIR_CAP_DYNAMIC_LIBRARIES         (1u << 4)
#define RN_AIR_CAP_RENDER_FUNCTION_POINTERS  (1u << 5)
#define RN_AIR_CAP_RENDER_DYNAMIC_LIBRARIES  (1u << 6)
uint32_t rn_air_probe_caps(const char *dir);

#ifdef __cplusplus
}
#endif
