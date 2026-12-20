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
    RN_AIR_ABI_LEGACY_60 = 1,  // 60-byte rn_air_binding, 3920-byte rn_air_kernel_info (stitching/516064e)
};

// Returns NULL for native layout so existing cache keys remain unchanged.
static inline const char *rn_air_abi_cache_tag(enum rn_air_abi_layout layout) {
    return layout == RN_AIR_ABI_LEGACY_60 ? "stitching-60-v1" : NULL;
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
