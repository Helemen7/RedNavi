// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors

// Pure ABI layout adaptation helpers shared by RedNaviMTL/rn_air.c and host tests.
#pragma once

#include "rn_air.h"
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#ifdef __APPLE__
#include <mach-o/loader.h>
#include <uuid/uuid.h>
#endif

enum rn_air_abi_layout {
    RN_AIR_ABI_NATIVE = 0,     // 68-byte rn_air_binding, 4432-byte rn_air_kernel_info
    RN_AIR_ABI_LEGACY_60 = 1,  // 60-byte rn_air_binding, >=3920-byte rn_air_kernel_info (stitching/516064e or ABI v2/v3)
};

// Mirrors the 23 uint32_t fields exported by rn_air_abi_layout_v1() in newer translators.
typedef struct {
    uint32_t binding_count;
    uint32_t binding_bytes;
    uint32_t binding_kind_offset;
    uint32_t binding_lod_offset;
    uint32_t kernel_info_bytes;
    uint32_t bindings_offset;
    uint32_t local_size_offset;
    uint32_t push_bytes_offset;
    uint32_t descriptor_set_offset;
    uint32_t render_targets_offset;
    uint32_t vertex_index_offset;
    uint32_t constant_bytes;
    uint32_t constant_data_offset;
    uint32_t threadgroup_bytes;
    uint32_t resources_bytes;
    uint32_t resource_mips_offset;
    uint32_t mip_bytes;
    uint32_t render_state_bytes;
    uint32_t render_rounding_offset;
    uint32_t attachment_bytes;
    uint32_t inline_layout_bytes;
    uint32_t inline_spans_offset;
    uint32_t inline_span_bytes;
} rn_air_abi_layout_v1_info;

// Returns NULL for native layout so existing cache keys remain unchanged.
static inline const char *rn_air_abi_cache_tag(enum rn_air_abi_layout layout) {
    return layout == RN_AIR_ABI_LEGACY_60 ? "stitching-60-v1" : NULL;
}

// Validate a translator's self-reported ABI v2/v3 layout against the native 68-byte
// and legacy 60-byte reflection layouts. Returns 0 on a safe match, non-zero otherwise.
static inline int rn_air_classify_abi_v1(int version, const rn_air_abi_layout_v1_info *l,
                                         enum rn_air_abi_layout *out) {
    if (!l || !out || (version != 2 && version != 3)) return 1;
    if (l->binding_count != RN_AIR_MAX_BINDINGS ||
        l->binding_kind_offset != offsetof(rn_air_binding, kind) ||
        l->binding_lod_offset != offsetof(rn_air_binding, lod_min) ||
        l->bindings_offset != offsetof(rn_air_kernel_info, bindings) ||
        l->constant_bytes != sizeof(rn_air_const) ||
        l->constant_data_offset != offsetof(rn_air_const, data) ||
        l->threadgroup_bytes != sizeof(rn_air_tg_length) ||
        l->kernel_info_bytes > sizeof(rn_air_kernel_info)) {
        return 1;
    }
    const uint32_t tail_base = (uint32_t)offsetof(rn_air_kernel_info, local_size);
    const uint32_t push_rel = (uint32_t)offsetof(rn_air_kernel_info, dispatch_push_bytes) - tail_base;
    const uint32_t set_rel = (uint32_t)offsetof(rn_air_kernel_info, set) - tail_base;
    const uint32_t rts_rel = (uint32_t)offsetof(rn_air_kernel_info, render_target_locations) - tail_base;
    const uint32_t vi_rel = (uint32_t)offsetof(rn_air_kernel_info, uses_vertex_index) - tail_base;

    if (l->binding_bytes == sizeof(rn_air_binding) &&
        l->local_size_offset == tail_base &&
        l->push_bytes_offset == tail_base + push_rel &&
        l->descriptor_set_offset == tail_base + set_rel &&
        l->render_targets_offset == tail_base + rts_rel &&
        l->vertex_index_offset == tail_base + vi_rel &&
        l->kernel_info_bytes == sizeof(rn_air_kernel_info)) {
        *out = RN_AIR_ABI_NATIVE;
        return 0;
    }

    const uint32_t stride60 = (uint32_t)offsetof(rn_air_binding, array_element);
    const uint32_t tail60 = (uint32_t)offsetof(rn_air_kernel_info, bindings) + RN_AIR_MAX_BINDINGS * stride60;
    const uint32_t min60 = tail60 + ((uint32_t)sizeof(rn_air_kernel_info) - tail_base);
    if (l->binding_bytes == stride60 &&
        l->local_size_offset == tail60 &&
        l->push_bytes_offset == tail60 + push_rel &&
        l->descriptor_set_offset == tail60 + set_rel &&
        l->render_targets_offset == tail60 + rts_rel &&
        l->vertex_index_offset == tail60 + vi_rel &&
        l->kernel_info_bytes >= min60) {
        *out = RN_AIR_ABI_LEGACY_60;
        return 0;
    }
    return 1;
}

// Expand a 60-byte-binding reflection record written into the prefix of a native
// 4432-byte rn_air_kernel_info buffer. Move the common tail first, then widen
// bindings backwards to avoid overlap, zeroing unsupported array fields and tail slots.
static inline int rn_air_expand_legacy60(rn_air_kernel_info *info) {
    enum {
        stride = offsetof(rn_air_binding, array_element),
        start = offsetof(rn_air_kernel_info, bindings),
        tail = offsetof(rn_air_kernel_info, local_size),
    };
    _Static_assert(stride == 60 && sizeof(rn_air_binding) == 68 && RN_AIR_MAX_BINDINGS == 64, "binding ABI");
    _Static_assert(start == 4 && tail == 4356 && sizeof(*info) == 4432, "reflection ABI");
    if (!info || info->binding_count > RN_AIR_MAX_BINDINGS) return 1;
    uint8_t *bytes = (uint8_t *)info;
    memmove(bytes + tail, bytes + start + RN_AIR_MAX_BINDINGS * stride, sizeof(*info) - tail);
    for (unsigned n = info->binding_count; n > 0; n--) {
        rn_air_binding *b = &info->bindings[n - 1];
        memmove(b, bytes + start + (n - 1) * stride, stride);
        b->array_element = b->array_count = 0;
    }
    memset(bytes + start + info->binding_count * sizeof(rn_air_binding), 0,
           (RN_AIR_MAX_BINDINGS - info->binding_count) * sizeof(rn_air_binding));
    return 0;
}

#ifdef __APPLE__
static inline int rn_air_macho_has_uuid(const void *base, const char *expected_uuid) {
    uuid_t expected;
    if (!base || !expected_uuid || uuid_parse(expected_uuid, expected)) return 0;
    const struct mach_header_64 *mh = (const struct mach_header_64 *)base;
    if (mh->magic != MH_MAGIC_64) return 0;
    const uint8_t *p = (const uint8_t *)(mh + 1);
    size_t left = mh->sizeofcmds;
    for (unsigned i = 0; i < mh->ncmds && left >= sizeof(struct load_command); i++) {
        struct load_command cmd;
        memcpy(&cmd, p, sizeof(cmd));
        if (cmd.cmdsize < sizeof(cmd) || cmd.cmdsize > left) return 0;
        if (cmd.cmd == LC_UUID) {
            return cmd.cmdsize == sizeof(struct uuid_command) &&
                   memcmp(p + offsetof(struct uuid_command, uuid), expected, sizeof(expected)) == 0;
        }
        p += cmd.cmdsize;
        left -= cmd.cmdsize;
    }
    return 0;
}
#endif
