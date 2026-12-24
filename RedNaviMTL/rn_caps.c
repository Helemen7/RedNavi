// rn_caps.c — the capability snapshot (ADA-04 slice 1). See rn_caps.h.
#include "rn_caps.h"
#include "rn_air.h"
#include <pthread.h>
#include <stdlib.h>
#include <string.h>

// Weak fallback for standalone host tests (rn_caps_test) that do not link rn_air.c.
// The real plugin links rn_air.c, whose strong rn_air_probe_caps inspects the resolved
// librn_air2spirv.dylib so Metal 3 shader capabilities never over-advertise an older translator.
#if defined(__GNUC__) || defined(__clang__)
__attribute__((weak)) uint32_t rn_air_probe_caps(const char *dir) {
    (void)dir;
    return RN_AIR_CAP_TILE_PIPELINES | RN_AIR_CAP_TESS_PIPELINES | RN_AIR_CAP_MESH_PIPELINES |
           RN_AIR_CAP_FUNCTION_POINTERS | RN_AIR_CAP_DYNAMIC_LIBRARIES |
           RN_AIR_CAP_RENDER_FUNCTION_POINTERS | RN_AIR_CAP_RENDER_DYNAMIC_LIBRARIES;
}
#endif

static rn_caps g_caps;
static int g_caps_ready;

static void rn_caps_add(const char *name, int answer, rn_caps_provenance prov) {
    if (g_caps.count >= sizeof(g_caps.entries) / sizeof(g_caps.entries[0])) return;
    g_caps.entries[g_caps.count].name = name;
    g_caps.entries[g_caps.count].answer = answer ? 1 : 0;
    g_caps.entries[g_caps.count].prov = prov;
    g_caps.count++;
}

static void rn_caps_add_limit(const char *name, double value, rn_caps_provenance prov) {
    if (g_caps.count >= sizeof(g_caps.entries) / sizeof(g_caps.entries[0])) return;
    g_caps.entries[g_caps.count].name = name;
    g_caps.entries[g_caps.count].value = value;
    g_caps.entries[g_caps.count].is_limit = 1;
    g_caps.entries[g_caps.count].prov = prov;
    g_caps.count++;
}

static void rn_caps_add_bounded_limit(const char *name, uint32_t hardware_limit, uint32_t implementation_limit) {
    const uint32_t effective = hardware_limit < implementation_limit ? hardware_limit : implementation_limit;
    rn_caps_add_limit(name, effective, RN_CAPS_PROBE);
}

static void rn_caps_dump_snapshot(const rn_caps *c, FILE *out);

static void rn_caps_init(void) {
    memset(&g_caps, 0, sizeof(g_caps));
    char err[200] = "";
    if (rn_vk_probe(NULL, &g_caps.probe, err, sizeof(err)) == 0) {
        g_caps.probe_valid = 1;
        fprintf(stderr, "rn_caps: RADV probed: %s\n", g_caps.probe.device_name);
    } else {
        fprintf(stderr, "rn_caps: RADV probe not available: %s\n", err);
    }
    const rn_vk_probe_info *p = g_caps.probe_valid ? &g_caps.probe : NULL;
    const uint32_t air_caps = p ? rn_air_probe_caps(NULL) : 0u;
    // Tile shaders stay opt-in (RN_MTL_TILE_SHADERS=1) until full in-pass attachment and
    // QuartzCore SPI semantics (dispatchThreadsPerTile:inRegion:) are implemented; advertising
    // them unconditionally breaks QuartzCore blurs, shadows, menu bar, and Dock backdrops.
    const char *tile_env = getenv("RN_MTL_TILE_SHADERS");
    const int tile_opt_in = tile_env && strcmp(tile_env, "1") == 0;
    const int has_tile = p && tile_opt_in && (air_caps & RN_AIR_CAP_TILE_PIPELINES) != 0;
    const int has_tess = (air_caps & RN_AIR_CAP_TESS_PIPELINES) != 0;
    const int has_fn_ptrs = (air_caps & RN_AIR_CAP_FUNCTION_POINTERS) != 0;
    const int has_dyn_libs = (air_caps & RN_AIR_CAP_DYNAMIC_LIBRARIES) != 0;
    const int has_render_fn_ptrs = (air_caps & RN_AIR_CAP_RENDER_FUNCTION_POINTERS) != 0;
    const int has_render_dyn_libs = (air_caps & RN_AIR_CAP_RENDER_DYNAMIC_LIBRARIES) != 0;
    g_caps.d24s8_native = p ? p->supports_d24s8 : 0;

    // The probe-backed capabilities compute.m answered through the dynCaps
    // table. Answers are bit-identical to the pre-registry behaviour: every
    // one of them is NO when the probe is not there.
    rn_caps_add("isBCTextureCompressionSupported", p && p->supports_bc, RN_CAPS_PROBE);
    rn_caps_add("supportsBCTextureCompression", p && p->supports_bc, RN_CAPS_PROBE);
    rn_caps_add("supportsMirrorClampToEdgeSamplerMode", p && p->supports_mirror_clamp_to_edge, RN_CAPS_PROBE);
    rn_caps_add("supportsSamplerReductionMode", p && p->supports_sampler_reduction_mode, RN_CAPS_PROBE);
    rn_caps_add("supportsDynamicAttributeStride", p && p->supports_dynamic_vstride, RN_CAPS_PROBE);
    rn_caps_add("supportsCountingOcclusionQuery", p && p->supports_occlusion_query, RN_CAPS_PROBE);
    rn_caps_add("supportsViewportAndScissorArray", p && p->supports_multi_viewport, RN_CAPS_PROBE);
    // The staged translator experiments: the hardware fact is probed, the
    // Metal answer stays behind the opt-in in compute.m (RN_MTL_SIMD_GROUP,
    // RN_MTL_NATIVE_FP16) until the translation is implemented. The registry
    // records the hardware fact with the gated provenance.
    rn_caps_add("hwSIMDGroup", p && p->supports_simd_group, RN_CAPS_PROBE_GATED);
    rn_caps_add("hwSIMDReduction", p && p->supports_simd_reduction, RN_CAPS_PROBE_GATED);
    rn_caps_add("hwSIMDShuffleAndFill", p && p->supports_simd_shuffle, RN_CAPS_PROBE_GATED);
    rn_caps_add("hwNativeFP16", p && p->supports_fp16, RN_CAPS_PROBE_GATED);
    // D24S8 is answered YES either way — natively where the hardware has it,
    // through the transparent D32S8 fallback otherwise — because the contract
    // is implemented on both paths. The native hardware fact is kept on the
    // snapshot itself for the path selection in rn_vk.
    rn_caps_add("isDepth24Stencil8PixelFormatSupported", p != NULL, RN_CAPS_STATIC_VERIFIED);

    // The static capability table migrated from compute.m (slice 2). Provenance
    // classes follow docs/architecture/CAPABILITY_MATRIX.md row by row: verified
    // answers have a contract test behind them, plain static ones still need one,
    // and every NO is an honest refusal of an unimplemented contract.
    rn_caps_add("supportsBufferlessClientStorageTexture", 1, RN_CAPS_STATIC);
    rn_caps_add("isHeadless", 0, RN_CAPS_STATIC_VERIFIED);
    rn_caps_add("supportsExtendedXR10Formats", 0, RN_CAPS_REFUSAL);
    rn_caps_add("supportsMemorylessRenderTargets", 0, RN_CAPS_REFUSAL);
    // Raster Order Groups require true ordered attachment fetch (VK_EXT_rasterization_order_attachment_access);
    // VK_EXT_fragment_shader_interlock alone is not backed by storage-image framebuffer fetch in rn_vk.c.
    rn_caps_add("supportsRasterOrderGroups", p && p->supports_ordered_fetch, RN_CAPS_PROBE);
    rn_caps_add("areRasterOrderGroupsSupported", p && p->supports_ordered_fetch, RN_CAPS_PROBE);
    rn_caps_add("supportsTileShaders", has_tile, RN_CAPS_PROBE_GATED);
    rn_caps_add("supportsUnalignedVertexFetch", 1, RN_CAPS_STATIC_VERIFIED);
    rn_caps_add("supportsYCBCRFormats12", 0, RN_CAPS_REFUSAL);
    rn_caps_add("supportsYCBCRPackedFormats12", 0, RN_CAPS_REFUSAL);
    rn_caps_add("supportsExpectedWakeupBeforeCommitDeadline", 0, RN_CAPS_REFUSAL);
    rn_caps_add("supports32BitFloatFiltering", 1, RN_CAPS_STATIC);
    rn_caps_add("supportsFloat16InfNanFiltering", 1, RN_CAPS_STATIC);
    rn_caps_add("supportsTextureSwizzle", 1, RN_CAPS_STATIC_VERIFIED);
    rn_caps_add("supportsQueryTextureLOD", 1, RN_CAPS_STATIC_VERIFIED);
    rn_caps_add("supportsInt64", 1, RN_CAPS_STATIC_VERIFIED);
    rn_caps_add("supportsBaseVertexInstanceDrawing", 1, RN_CAPS_STATIC_VERIFIED);
    rn_caps_add("supportsFragmentBufferWrites", 1, RN_CAPS_STATIC);
    rn_caps_add("supportsRenderTextureWrites", 1, RN_CAPS_STATIC);
    rn_caps_add("supportsExtendedVertexFormats", 1, RN_CAPS_STATIC);
    rn_caps_add("supportsInvariantVertexPosition", 1, RN_CAPS_STATIC);
    rn_caps_add("supportsNonUniformThreadgroupSize", 1, RN_CAPS_STATIC_VERIFIED);
    rn_caps_add("supportsShaderMinLODClamp", 1, RN_CAPS_STATIC);
    rn_caps_add("supportsSamplerCompareFunction", 1, RN_CAPS_STATIC_VERIFIED);
    rn_caps_add("supportsBlackOrWhiteSamplerBorderColors", 1, RN_CAPS_STATIC);
    rn_caps_add("supportsFastMathInfNaNPropagation", 1, RN_CAPS_STATIC);
    rn_caps_add("supportsFixedLinePointFillDepthGradient", 1, RN_CAPS_STATIC);
    rn_caps_add("supportsRelaxedTextureViewRequirements", 1, RN_CAPS_STATIC_VERIFIED);
    rn_caps_add("supportsTextureOutOfBoundsReads", 1, RN_CAPS_STATIC);
    rn_caps_add("supportsLinearTextureFromSharedBuffer", 1, RN_CAPS_STATIC);
    rn_caps_add("supportsPullModelInterpolation", p && p->supports_barycentric, RN_CAPS_PROBE);
    rn_caps_add("supportsSharedTextureHandles", 1, RN_CAPS_STATIC_VERIFIED);
    rn_caps_add("supportsBGR10A2", 1, RN_CAPS_STATIC_VERIFIED);
    rn_caps_add("supportsIndirectDrawAndDispatch", 1, RN_CAPS_STATIC_VERIFIED);
    rn_caps_add("supportsRaytracing", p && p->supports_ray_tracing, RN_CAPS_PROBE);
    rn_caps_add("supportsRaytracingFromRender", p && p->supports_ray_tracing, RN_CAPS_PROBE);
    rn_caps_add("supportsFunctionPointers", p && has_fn_ptrs, RN_CAPS_PROBE);
    rn_caps_add("supportsFunctionPointersFromRender", p && has_render_fn_ptrs, RN_CAPS_PROBE);
    rn_caps_add("supportsDynamicLibraries", p && has_dyn_libs, RN_CAPS_PROBE);
    rn_caps_add("supportsRenderDynamicLibraries", p && has_render_dyn_libs, RN_CAPS_PROBE);
    rn_caps_add("supportsBinaryArchives", 0, RN_CAPS_REFUSAL);
    rn_caps_add("supportsBinaryLibraries", 0, RN_CAPS_REFUSAL);
    rn_caps_add("supportsPrimitiveMotionBlur", 0, RN_CAPS_REFUSAL);
    rn_caps_add("supportsShaderBarycentricCoordinates", p && p->supports_barycentric, RN_CAPS_PROBE);
    rn_caps_add("areBarycentricCoordsSupported", p && p->supports_barycentric, RN_CAPS_PROBE);
    rn_caps_add("supportsWritableArrayOfTextures", p && p->supports_descriptor_indexing, RN_CAPS_PROBE);
    rn_caps_add("supports32BitMSAA", p && p->supports_32bit_msaa, RN_CAPS_PROBE);
    rn_caps_add("areProgrammableSamplePositionsSupported", p && p->supports_sample_locations, RN_CAPS_PROBE);
    rn_caps_add("supportsProgrammableSamplePositions", p && p->supports_sample_locations, RN_CAPS_PROBE);

    // Physical limits are intersected with the plug-in's existing supported
    // maxima. The binding-model and ABI limits below remain implementation facts.
    const rn_vk_probe_info *limits = &g_caps.probe;
    rn_caps_add_bounded_limit("maxTextureWidth1D", limits->max_image_1d, 16384);
    rn_caps_add_bounded_limit("maxTextureWidth2D", limits->max_image_2d, 16384);
    rn_caps_add_bounded_limit("maxTextureHeight2D", limits->max_image_2d, 16384);
    rn_caps_add_bounded_limit("maxTextureWidth3D", limits->max_image_3d, 2048);
    rn_caps_add_bounded_limit("maxTextureHeight3D", limits->max_image_3d, 2048);
    rn_caps_add_bounded_limit("maxTextureDepth3D", limits->max_image_3d, 2048);
    rn_caps_add_bounded_limit("maxTextureDimensionCube", limits->max_image_cube, 16384);
    rn_caps_add_bounded_limit("maxTextureLayers", limits->max_image_layers, 2048);
    rn_caps_add_bounded_limit("maxColorAttachments", limits->max_color_attachments, 8);
    rn_caps_add_limit("maxVertexBuffers", 31, RN_CAPS_STATIC);
    rn_caps_add_limit("maxFragmentBuffers", 31, RN_CAPS_STATIC);
    rn_caps_add_limit("maxComputeBuffers", 31, RN_CAPS_STATIC);
    rn_caps_add_limit("maxTileBuffers", has_tile ? 31 : 0, RN_CAPS_PROBE_GATED);
    rn_caps_add_limit("maxVertexTextures", RN_MTL_MAX_TEXTURES, RN_CAPS_STATIC);
    rn_caps_add_limit("maxFragmentTextures", RN_MTL_MAX_TEXTURES, RN_CAPS_STATIC);
    rn_caps_add_limit("maxComputeTextures", RN_MTL_MAX_TEXTURES, RN_CAPS_STATIC);
    rn_caps_add_limit("maxTileTextures", has_tile ? RN_MTL_MAX_TEXTURES : 0, RN_CAPS_PROBE_GATED);
    rn_caps_add_limit("maxVertexSamplers", 16, RN_CAPS_STATIC);
    rn_caps_add_limit("maxFragmentSamplers", 16, RN_CAPS_STATIC);
    rn_caps_add_limit("maxComputeSamplers", 16, RN_CAPS_STATIC);
    rn_caps_add_limit("maxTileSamplers", has_tile ? 16 : 0, RN_CAPS_PROBE_GATED);
    rn_caps_add_bounded_limit("maxVertexAttributes", limits->max_vertex_attributes, 31);
    rn_caps_add_limit("maxComputeAttributes", 31, RN_CAPS_STATIC);
    rn_caps_add_limit("maxInterpolants", 32, RN_CAPS_STATIC);
    rn_caps_add_limit("maxInterpolatedComponents", 124, RN_CAPS_STATIC);
    rn_caps_add_bounded_limit("maxTotalComputeThreadsPerThreadgroup", limits->max_compute_invocations, 1024);
    rn_caps_add_bounded_limit("maxComputeThreadgroupMemory", limits->max_compute_shared_memory, 32768);
    rn_caps_add_limit("maxConstantBufferArguments", 31, RN_CAPS_STATIC);
    rn_caps_add_limit("maxFunctionConstantIndices", 65536, RN_CAPS_STATIC);
    rn_caps_add_limit("maxLineWidth", 1, RN_CAPS_STATIC);
    rn_caps_add_limit("maxPointSize", 511, RN_CAPS_STATIC);
    rn_caps_add_limit("maxBufferLength", 2147483648.0, RN_CAPS_STATIC);
    rn_caps_add_limit("maxFramebufferStorageBits", 256, RN_CAPS_STATIC);
    rn_caps_add_limit("maxVertexInlineDataSize", 4096, RN_CAPS_STATIC);
    rn_caps_add_limit("maxFragmentInlineDataSize", 4096, RN_CAPS_STATIC);
    rn_caps_add_limit("maxComputeInlineDataSize", 4096, RN_CAPS_STATIC);
    rn_caps_add_limit("maxTileInlineDataSize", has_tile ? 4096 : 0, RN_CAPS_PROBE_GATED);
    rn_caps_add_limit("maxCustomSamplePositions", p ? p->max_custom_sample_positions : 0, RN_CAPS_PROBE);
    rn_caps_add_limit("maxTessellationFactor", (p && p->supports_tessellation && has_tess) ? 64 : 0, RN_CAPS_PROBE);
    {
        const uint32_t uabS = (p && p->max_uab_samplers) ? (p->max_uab_samplers > 65536u ? 65536u : p->max_uab_samplers) : (p ? 4096u : 0u);
        rn_caps_add_limit("maxArgumentBufferSamplerCount", uabS, RN_CAPS_PROBE);
    }
    rn_caps_add_limit("recommendedMaxWorkingSetSize", p ? (double)p->device_local_memory_bytes : 0.0, RN_CAPS_PROBE);
    rn_caps_add_limit("linearTextureAlignmentBytes", 256, RN_CAPS_STATIC);
    rn_caps_add_limit("deviceLinearTextureAlignmentBytes", 256, RN_CAPS_STATIC);
    rn_caps_add_limit("deviceLinearReadOnlyTextureAlignmentBytes", 256, RN_CAPS_STATIC);
    rn_caps_add_limit("linearTextureArrayAlignmentBytes", 0, RN_CAPS_STATIC);
    rn_caps_add_limit("linearTextureArrayAlignmentSlice", 0, RN_CAPS_STATIC);
    rn_caps_add_limit("iosurfaceTextureAlignmentBytes", 16, RN_CAPS_STATIC);
    rn_caps_add_limit("iosurfaceReadOnlyTextureAlignmentBytes", 16, RN_CAPS_STATIC);
    rn_caps_add_limit("minConstantBufferAlignmentBytes",
        limits->buffer_offset_alignment > 32 ? limits->buffer_offset_alignment : 32, RN_CAPS_PROBE);
    rn_caps_add_limit("minBufferNoCopyAlignmentBytes", 4096, RN_CAPS_STATIC);
    rn_caps_add_limit("maxComputeThreadgroupMemoryAlignmentBytes", 16, RN_CAPS_STATIC);

    g_caps_ready = 1;
    if (getenv("RN_CAPS_DUMP")) rn_caps_dump_snapshot(&g_caps, stderr);
}

const rn_caps *rn_caps_snapshot(void) {
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    pthread_once(&once, rn_caps_init);
    return &g_caps;
}

const rn_vk_probe_info *rn_caps_probe(void) {
    const rn_caps *c = rn_caps_snapshot();
    return c->probe_valid ? &c->probe : NULL;
}

int rn_caps_answer(const char *name, rn_caps_provenance *prov) {
    const rn_caps *c = rn_caps_snapshot();
    for (unsigned i = 0; i < c->count; i++) {
        if (!c->entries[i].is_limit && !strcmp(c->entries[i].name, name)) {
            if (prov) *prov = c->entries[i].prov;
            return c->entries[i].answer;
        }
    }
    if (prov) *prov = RN_CAPS_REFUSAL;
    return 0;
}

double rn_caps_limit(const char *name, rn_caps_provenance *prov) {
    const rn_caps *c = rn_caps_snapshot();
    for (unsigned i = 0; i < c->count; i++) {
        if (c->entries[i].is_limit && !strcmp(c->entries[i].name, name)) {
            if (prov) *prov = c->entries[i].prov;
            return c->entries[i].value;
        }
    }
    if (prov) *prov = RN_CAPS_REFUSAL;
    return 0;
}

const char *rn_caps_provenance_name(rn_caps_provenance prov) {
    switch (prov) {
        case RN_CAPS_REFUSAL: return "refusal";
        case RN_CAPS_STATIC: return "static";
        case RN_CAPS_STATIC_VERIFIED: return "static-verified";
        case RN_CAPS_PROBE: return "probe";
        case RN_CAPS_PROBE_GATED: return "probe-gated";
    }
    return "?";
}

static void rn_caps_dump_snapshot(const rn_caps *c, FILE *out) {
    fprintf(out, "rn_caps probe_valid=%d device=%s d24s8_native=%d\n",
        c->probe_valid, c->probe_valid ? c->probe.device_name : "-", c->d24s8_native);
    for (unsigned i = 0; i < c->count; i++)
        if (c->entries[i].is_limit)
            fprintf(out, "rn_caps name=%s limit=%g provenance=%s\n",
                c->entries[i].name, c->entries[i].value, rn_caps_provenance_name(c->entries[i].prov));
        else
            fprintf(out, "rn_caps name=%s answer=%d provenance=%s\n",
                c->entries[i].name, c->entries[i].answer, rn_caps_provenance_name(c->entries[i].prov));
}

void rn_caps_dump(FILE *out) {
    rn_caps_dump_snapshot(rn_caps_snapshot(), out);
}
