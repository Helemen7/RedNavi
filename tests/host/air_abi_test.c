// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors

#include <assert.h>
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include "rn_air_abi.h"

static void check_count(uint32_t count) {
    enum { stride = 60, start = 4, tail_src = start + 64 * stride };
    rn_air_kernel_info info;
    memset(&info, 0xAA, sizeof(info));
    uint8_t *bytes = (uint8_t *)&info;
    info.binding_count = count;
    for (uint32_t i = 0; i < count; i++) {
        uint8_t rec[stride];
        memset(rec, 0, sizeof(rec));
        uint32_t metal_index = 100 + i;
        uint32_t binding = i;
        uint32_t writable = i & 1;
        uint32_t kind = (i % 3);
        memcpy(rec + 0, &metal_index, 4);
        memcpy(rec + 4, &binding, 4);
        memcpy(rec + 8, &writable, 4);
        memcpy(rec + 12, &kind, 4);
        memcpy(bytes + start + i * stride, rec, stride);
    }
    const uint32_t local_size[3] = {8, 4, 2};
    const uint32_t spec_ids[3] = {10, 11, 12};
    const uint32_t push = 48;
    const uint32_t set = 1;
    const uint32_t rt_count = 2;
    const uint32_t rt_locs[8] = {0, 3, 0, 0, 0, 0, 0, 0};
    const uint32_t uses_vid = 1, uses_iid = 1;
    uint8_t *t = bytes + tail_src;
    memcpy(t + 0, local_size, sizeof(local_size));
    memcpy(t + 12, spec_ids, sizeof(spec_ids));
    memcpy(t + 24, &push, 4);
    memcpy(t + 28, &set, 4);
    memcpy(t + 32, &rt_count, 4);
    memcpy(t + 36, rt_locs, sizeof(rt_locs));
    memcpy(t + 68, &uses_vid, 4);
    memcpy(t + 72, &uses_iid, 4);

    assert(rn_air_expand_legacy60(&info) == 0);
    assert(info.binding_count == count);
    assert(info.local_size[0] == 8 && info.local_size[1] == 4 && info.local_size[2] == 2);
    assert(info.local_size_spec_ids[0] == 10 && info.local_size_spec_ids[2] == 12);
    assert(info.dispatch_push_bytes == 48);
    assert(info.set == 1 && info.render_target_count == 2);
    assert(info.render_target_locations[0] == 0 && info.render_target_locations[1] == 3);
    assert(info.uses_vertex_index == 1 && info.uses_instance_index == 1);
    for (uint32_t i = 0; i < count; i++) {
        assert(info.bindings[i].metal_index == 100 + i);
        assert(info.bindings[i].binding == i);
        assert(info.bindings[i].writable == (i & 1));
        assert(info.bindings[i].kind == (i % 3));
        assert(info.bindings[i].array_element == 0);
        assert(info.bindings[i].array_count == 0);
    }
    for (uint32_t i = count; i < RN_AIR_MAX_BINDINGS; i++) {
        uint8_t zero[sizeof(rn_air_binding)] = {0};
        assert(memcmp(&info.bindings[i], zero, sizeof(zero)) == 0);
    }
}

int main(void) {
    assert(rn_air_abi_cache_tag(RN_AIR_ABI_NATIVE) == NULL);
    assert(rn_air_abi_cache_tag(RN_AIR_ABI_LEGACY_60) != NULL);
    assert(strcmp(rn_air_abi_cache_tag(RN_AIR_ABI_LEGACY_60), "stitching-60-v1") == 0);

    check_count(0);
    check_count(1);
    check_count(2);
    check_count(63);
    check_count(64);

    rn_air_kernel_info bad = {0};
    bad.binding_count = 65;
    assert(rn_air_expand_legacy60(&bad) != 0);
    bad.binding_count = UINT32_MAX;
    assert(rn_air_expand_legacy60(&bad) != 0);
    assert(rn_air_expand_legacy60(NULL) != 0);

    // Runtime ABI v1 classification: native 68-byte, ABI v2/v3 60-byte, and malformed layouts.
    enum rn_air_abi_layout out = RN_AIR_ABI_NATIVE;
    rn_air_abi_layout_v1_info v3_60 = {
        .binding_count = 64, .binding_bytes = 60, .binding_kind_offset = 12, .binding_lod_offset = 52,
        .kernel_info_bytes = 3928, .bindings_offset = 4, .local_size_offset = 3844,
        .push_bytes_offset = 3868, .descriptor_set_offset = 3872, .render_targets_offset = 3880,
        .vertex_index_offset = 3912, .constant_bytes = 32, .constant_data_offset = 24,
        .threadgroup_bytes = 8,
    };
    assert(rn_air_classify_abi_v1(3, &v3_60, &out) == 0 && out == RN_AIR_ABI_LEGACY_60);
    rn_air_abi_layout_v1_info v2_60 = v3_60;
    v2_60.kernel_info_bytes = 3920;
    assert(rn_air_classify_abi_v1(2, &v2_60, &out) == 0 && out == RN_AIR_ABI_LEGACY_60);

    rn_air_abi_layout_v1_info native68 = v3_60;
    native68.binding_bytes = 68;
    native68.kernel_info_bytes = 4432;
    native68.local_size_offset = 4356;
    native68.push_bytes_offset = 4380;
    native68.descriptor_set_offset = 4384;
    native68.render_targets_offset = 4392;
    native68.vertex_index_offset = 4424;
    assert(rn_air_classify_abi_v1(3, &native68, &out) == 0 && out == RN_AIR_ABI_NATIVE);

    rn_air_abi_layout_v1_info overflow = v3_60;
    overflow.kernel_info_bytes = 4433;
    assert(rn_air_classify_abi_v1(3, &overflow, &out) != 0);
    assert(rn_air_classify_abi_v1(1, &v3_60, &out) != 0);
    assert(rn_air_classify_abi_v1(4, &v3_60, &out) != 0);
    rn_air_abi_layout_v1_info short60 = v3_60;
    short60.kernel_info_bytes = 3919;
    assert(rn_air_classify_abi_v1(3, &short60, &out) != 0);
    rn_air_abi_layout_v1_info bad_set = v3_60;
    bad_set.descriptor_set_offset = 3876;
    assert(rn_air_classify_abi_v1(3, &bad_set, &out) != 0);

    puts("air_abi_test: ok");
    return 0;
}
