// Verify the capability registry's invariants (ADA-04, issue #10). Runs without
// an ICD: where the probe fails the registry must degrade to truthful NOs, and
// where it succeeds the answers must agree with the probe facts bit for bit.
#include <assert.h>
#include <stdlib.h>
#include <string.h>
#include "../../RedNaviMTL/rn_vk.c"
void rn_log(const char *fmt, ...) { (void)fmt; }
static int caps_test_probe(const char *, rn_vk_probe_info *, char *, size_t);
#define rn_vk_probe caps_test_probe
#include "../../RedNaviMTL/rn_caps.c"
#undef rn_vk_probe

static int fixture;
static int caps_test_probe(const char *dir, rn_vk_probe_info *out, char *err, size_t len) {
    if (!fixture) return rn_vk_probe(dir, out, err, len);
    *out = (rn_vk_probe_info){.device_name = "interlock-only fixture",
        .supports_pixel_interlock = 1, .buffer_offset_alignment = 256};
    return 0;
}

int main(int argc, char **argv) {
    fixture = argc == 2 && !strcmp(argv[1], "--interlock-only");
    // The snapshot is one per process and stable.
    const rn_caps *a = rn_caps_snapshot();
    const rn_caps *b = rn_caps_snapshot();
    assert(a && a == b);

    const rn_vk_probe_info *p = rn_caps_probe();
    assert((p != NULL) == (a->probe_valid != 0));
    if (p) assert(p == &a->probe);

    // Unknown capability names are refusals, never successes.
    rn_caps_provenance prov = RN_CAPS_PROBE;
    assert(rn_caps_answer("supportsNoSuchCapability", &prov) == 0);
    assert(prov == RN_CAPS_REFUSAL);
    assert(rn_caps_answer("", &prov) == 0 && prov == RN_CAPS_REFUSAL);

    // Probe-backed answers agree with the probe facts bit for bit, and every
    // probe-provenance entry is NO when the probe is not there.
    struct { const char *name; unsigned field; } probeCaps[] = {
        {"isBCTextureCompressionSupported", offsetof(rn_vk_probe_info, supports_bc)},
        {"supportsBCTextureCompression", offsetof(rn_vk_probe_info, supports_bc)},
        {"supportsMirrorClampToEdgeSamplerMode", offsetof(rn_vk_probe_info, supports_mirror_clamp_to_edge)},
        {"supportsSamplerReductionMode", offsetof(rn_vk_probe_info, supports_sampler_reduction_mode)},
        {"supportsDynamicAttributeStride", offsetof(rn_vk_probe_info, supports_dynamic_vstride)},
        {"supportsCountingOcclusionQuery", offsetof(rn_vk_probe_info, supports_occlusion_query)},
        {"supportsViewportAndScissorArray", offsetof(rn_vk_probe_info, supports_multi_viewport)},
    };
    for (unsigned i = 0; i < sizeof(probeCaps) / sizeof(probeCaps[0]); i++) {
        const int answer = rn_caps_answer(probeCaps[i].name, &prov);
        assert(prov == RN_CAPS_PROBE);
        const int fact = p ? *(const int *)((const char *)p + probeCaps[i].field) : 0;
        assert(answer == (fact != 0));
        if (!p) assert(answer == 0);
    }

    // The experiment-gated facts are probed but never YES without the probe.
    static const char *const gated[] = {"hwSIMDGroup", "hwSIMDReduction", "hwSIMDShuffleAndFill", "hwNativeFP16"};
    for (unsigned i = 0; i < 4; i++) {
        const int answer = rn_caps_answer(gated[i], &prov);
        assert(prov == RN_CAPS_PROBE_GATED);
        if (!p) assert(answer == 0);
    }

    // D24S8: YES exactly when the probe is valid (native or transparently
    // emulated), and the native hardware fact rides on the snapshot.
    assert(rn_caps_answer("isDepth24Stencil8PixelFormatSupported", &prov) == (p ? 1 : 0));
    assert(prov == RN_CAPS_STATIC_VERIFIED);
    if (p) assert((a->d24s8_native != 0) == (p->supports_d24s8 != 0));

    // The dump is one machine-readable line per entry plus the header.
    char *buf = NULL;
    size_t len = 0;
    FILE *mem = tmpfile();
    assert(mem);
    rn_caps_dump(mem);
    fflush(mem);
    fseek(mem, 0, SEEK_END);
    len = (size_t)ftell(mem);
    fseek(mem, 0, SEEK_SET);
    buf = malloc(len + 1);
    assert(buf && fread(buf, 1, len, mem) == len);
    buf[len] = 0;
    fclose(mem);
    assert(strstr(buf, "rn_caps probe_valid=") == buf);
    unsigned lines = 0, entries = 0;
    for (const char *s = buf; *s; s++) if (*s == '\n') lines++;
    for (const char *s = buf; (s = strstr(s, "rn_caps name=")); s += 5) entries++;
    assert(entries == a->count);
    assert(lines == a->count + 1);
    assert(strstr(buf, "provenance=probe") || !p);
    free(buf);

    // The migrated static tables and newly probe-backed Metal 3 capabilities.
    assert(rn_caps_answer("isHeadless", &prov) == 0 && prov == RN_CAPS_STATIC_VERIFIED);
    assert(rn_caps_answer("supportsInt64", &prov) == 1 && prov == RN_CAPS_STATIC_VERIFIED);
    assert(rn_caps_answer("supportsRaytracing", &prov) == (p && p->supports_ray_tracing ? 1 : 0) && prov == RN_CAPS_PROBE);
    const int ordered = p && p->supports_ordered_fetch;
    assert(rn_caps_answer("supportsRasterOrderGroups", &prov) == ordered && prov == RN_CAPS_PROBE);
    assert(rn_caps_answer("areRasterOrderGroupsSupported", &prov) == ordered && prov == RN_CAPS_PROBE);
    const char *tile = getenv("RN_MTL_TILE_SHADERS");
    const int has_tile = p && tile && !strcmp(tile, "1");
    assert(rn_caps_answer("supportsTileShaders", &prov) == has_tile && prov == RN_CAPS_PROBE_GATED);
    assert(rn_caps_answer("supportsFunctionPointers", &prov) == (p ? 1 : 0) && prov == RN_CAPS_PROBE);
    assert(rn_caps_answer("supportsFunctionPointersFromRender", &prov) == (p ? 1 : 0) && prov == RN_CAPS_PROBE);
    assert(rn_caps_answer("supportsDynamicLibraries", &prov) == (p ? 1 : 0) && prov == RN_CAPS_PROBE);
    assert(rn_caps_answer("supportsRenderDynamicLibraries", &prov) == (p ? 1 : 0) && prov == RN_CAPS_PROBE);
    assert(rn_caps_answer("supportsShaderBarycentricCoordinates", &prov) == (p && p->supports_barycentric ? 1 : 0) && prov == RN_CAPS_PROBE);
    assert(rn_caps_answer("supportsSharedTextureHandles", &prov) == 1 && prov == RN_CAPS_STATIC_VERIFIED);
    assert(rn_caps_answer("supportsMemorylessRenderTargets", &prov) == 0 && prov == RN_CAPS_REFUSAL);
    assert(rn_caps_answer("supports32BitFloatFiltering", &prov) == 1 && prov == RN_CAPS_STATIC);
    assert(rn_caps_answer("supportsTextureSwizzle", &prov) == 1 && prov == RN_CAPS_STATIC_VERIFIED);

    // Physical limits are bounded by both the probe and the implementation.
    const struct { const char *name; uint32_t hardware, maximum; } bounds[] = {
        {"maxTextureWidth2D", p ? p->max_image_2d : 0, 16384},
        {"maxTextureDepth3D", p ? p->max_image_3d : 0, 2048},
        {"maxColorAttachments", p ? p->max_color_attachments : 0, 8},
        {"maxVertexAttributes", p ? p->max_vertex_attributes : 0, 31},
        {"maxTotalComputeThreadsPerThreadgroup", p ? p->max_compute_invocations : 0, 1024},
        {"maxComputeThreadgroupMemory", p ? p->max_compute_shared_memory : 0, 32768},
    };
    for (size_t i = 0; i < sizeof(bounds) / sizeof(bounds[0]); i++) {
        const uint32_t want = bounds[i].hardware < bounds[i].maximum ? bounds[i].hardware : bounds[i].maximum;
        assert(rn_caps_limit(bounds[i].name, &prov) == want && prov == RN_CAPS_PROBE);
    }
    // Implementation-owned limits retain their existing contract.
    assert(rn_caps_limit("maxBufferLength", &prov) == 2147483648.0);
    assert(rn_caps_limit("maxFragmentTextures", &prov) == RN_MTL_MAX_TEXTURES);
    assert(rn_caps_limit("maxTileBuffers", &prov) == (has_tile ? 31 : 0) && prov == RN_CAPS_PROBE_GATED);
    assert(rn_caps_limit("maxTileTextures", &prov) == (has_tile ? RN_MTL_MAX_TEXTURES : 0) && prov == RN_CAPS_PROBE_GATED);
    assert(rn_caps_limit("maxTileSamplers", &prov) == (has_tile ? 16 : 0) && prov == RN_CAPS_PROBE_GATED);
    assert(rn_caps_limit("maxTileInlineDataSize", &prov) == (has_tile ? 4096 : 0) && prov == RN_CAPS_PROBE_GATED);
    assert(rn_caps_limit("maxTessellationFactor", &prov) == ((p && p->supports_tessellation) ? 64 : 0) && prov == RN_CAPS_PROBE);
    assert(rn_caps_limit("maxCustomSamplePositions", &prov) == (p ? p->max_custom_sample_positions : 0) && prov == RN_CAPS_PROBE);
    assert(rn_caps_limit("minConstantBufferAlignmentBytes", &prov) ==
        (p && p->buffer_offset_alignment > 32 ? p->buffer_offset_alignment : 32) && prov == RN_CAPS_PROBE);
    // Limit names are not capabilities and vice versa; unknown limits refuse.
    assert(rn_caps_answer("maxTextureWidth2D", &prov) == 0 && prov == RN_CAPS_REFUSAL);
    assert(rn_caps_limit("supportsInt64", &prov) == 0 && prov == RN_CAPS_REFUSAL);
    assert(rn_caps_limit("maxNoSuchLimit", &prov) == 0 && prov == RN_CAPS_REFUSAL);

    printf("rn_caps registry invariants: PASS (probe %s, %u entries)\n",
        p ? "valid" : "unavailable", a->count);
    return 0;
}
