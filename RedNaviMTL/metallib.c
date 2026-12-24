// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors

#include "metallib.h"
#include <string.h>

static uint64_t rd64(const uint8_t *p) { uint64_t v = 0; for (int i = 7; i >= 0; i--) v = v << 8 | p[i]; return v; }
static uint32_t rd32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static uint32_t rd16(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8; }
static uint32_t rdbe32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
static uint64_t rdbe64(const uint8_t *p) { return (uint64_t)rdbe32(p) << 32 | rdbe32(p + 4); }

int rn_metallib_air_slice(const uint8_t *d, size_t n, size_t *offset, size_t *length) {
    if (n < 8) return 1;
    if (!memcmp(d, "MTLB", 4)) { *offset = 0; *length = n; return 0; }
    const uint32_t magic = rdbe32(d), count = rdbe32(d + 4);
    const int wide = magic == 0xcafebabf;
    if (!wide && magic != 0xcafebabe && magic != 0xcbfebabe) return 1;
    const size_t record_size = wide ? 32 : 20;
    if (count > (n - 8) / record_size) return 1;
    for (uint32_t i = 0; i < count; i++) {
        const uint8_t *record = d + 8 + record_size * i;
        if (rdbe32(record) != 0x01000017) continue;
        const uint64_t start = wide ? rdbe64(record + 8) : rdbe32(record + 8);
        const uint64_t size = wide ? rdbe64(record + 16) : rdbe32(record + 12);
        if (start < 8 + count * record_size || start > n || size > n - start || size < 0x58 ||
            memcmp(d + start, "MTLB", 4)) return 1;
        *offset = (size_t)start;
        *length = (size_t)size;
        return 0;
    }
    return 1;
}

int rn_metallib_parse(const uint8_t *d, size_t n, rn_mtl_func *out, unsigned max, unsigned *count) {
    if (count) *count = 0;
    if (n < 0x58 || memcmp(d, "MTLB", 4)) return 1;
    const uint64_t fl_off = rd64(d + 0x18), fl_size = rd64(d + 0x20),
                   pub_off = rd64(d + 0x28), pub_size = rd64(d + 0x30),
                   bc_off = rd64(d + 0x48), bc_size = rd64(d + 0x50);
    if (fl_off > n || fl_size > n - fl_off || fl_size < 1 || bc_off > n || bc_size > n - bc_off) return 2;
    const int have_pub = pub_off <= n && pub_size <= n - pub_off && pub_size >= 4;
    // the size at 0x20 counts the bytes after the u32 count
    if (n - fl_off < 4 || fl_size > n - fl_off - 4) return 2;
    const uint32_t cnt = rd32(d + fl_off);
    const uint8_t *p = d + fl_off + 4, *fl_end = p + fl_size;
    unsigned found = 0;
    for (uint32_t f = 0; f < cnt; f++) {
        if (fl_end - p < 4) return 3;
        const uint32_t sz = rd32(p);
        if (sz < 8 || (uint64_t)(fl_end - p) < sz) return 3;
        const uint8_t *q = p + 4, *e = p + sz;
        rn_mtl_func fn;
        memset(&fn, 0, sizeof(fn));
        fn.patch_control_point_count = -1;
        uint64_t offt[3] = {0, 0, 0};
        int have_offt = 0, have_size = 0, have_type = 0;
        while (e - q >= 4) {
            if (!memcmp(q, "ENDT", 4)) break;
            if (e - q < 6) return 3;
            const uint32_t len = rd16(q + 4);
            const uint8_t *data = q + 6;
            if ((uint64_t)(e - data) < len) return 3;
            if (!memcmp(q, "NAME", 4)) {
                if (!len || !data[0] || !memchr(data, 0, len)) return 4;
                fn.name = (const char *)data;
            } else if (!memcmp(q, "TYPE", 4) && len >= 1) { fn.type = data[0]; have_type = 1; }
            else if (!memcmp(q, "OFFT", 4) && len >= 24) { for (int i = 0; i < 3; i++) offt[i] = rd64(data + 8 * i); have_offt = 1; }
            else if (!memcmp(q, "MDSZ", 4) && len >= 8) { fn.bitcode_size = rd64(data); have_size = 1; }
            else if (!memcmp(q, "TESS", 4) && len == 1) {
                const uint8_t b = data[0];
                const uint8_t pk = b & 3u;
                const uint8_t cp = b >> 2;
                if (pk == 1 || pk == 2) fn.patch_type = pk;
                if (cp >= 1 && cp <= 32) fn.patch_control_point_count = (int8_t)cp;
                else if (cp == 63) fn.patch_control_point_count = -1;
            }
            q = data + len;
        }
        if (!fn.name || !have_type || !have_offt || !have_size) return 4;
        if (offt[2] > bc_size || fn.bitcode_size > bc_size - offt[2] || fn.bitcode_size < 4) return 5;
        fn.bitcode_off = bc_off + offt[2];
        // LLVM bitcode, plain ("BC" 0xC0DE) or in the wrapper (0x0B17C0DE)
        const uint8_t *bc = d + fn.bitcode_off;
        const int plain = bc[0] == 'B' && bc[1] == 'C' && bc[2] == 0xC0 && bc[3] == 0xDE;
        const int wrapped = bc[0] == 0xDE && bc[1] == 0xC0 && bc[2] == 0x17 && bc[3] == 0x0B;
        if (!plain && !wrapped) return 6;
        if (have_pub && offt[0] <= pub_size && pub_size - offt[0] >= 4) {
            const uint32_t psz = rd32(d + pub_off + offt[0]);
            if (psz >= 4 && psz <= pub_size - offt[0]) {
                fn.pub_off = pub_off + offt[0];
                fn.pub_size = psz;
            }
        }
        if (found < max && out) out[found] = fn;
        found++;
        p += sz;
    }
    if (count) *count = found;
    return 0;
}

int rn_metallib_dependencies(const uint8_t *d, size_t n, const char **out, unsigned max, unsigned *count) {
    *count = 0;
    if (n < 0x58 || memcmp(d, "MTLB", 4)) return 1;
    const uint64_t table = rd64(d + 0x18), length = rd64(d + 0x20);
    if (table > n || n - table < 4 || length > n - table - 4) return 1;
    uint64_t metadata = rd64(d + 0x28);
    if (!metadata) metadata = rd64(d + 0x48);
    if (metadata > n || metadata < table + 4 + length) return 1;
    const uint8_t *end = d + metadata;
    const uint8_t *region = NULL;
    size_t region_length = 0;
    for (const uint8_t *tag = d + table + 4 + length; end - tag >= 6;) {
        if (!memcmp(tag, "ENDT", 4)) break;
        const size_t size = rd16(tag + 4);
        if (size > (size_t)(end - tag - 6)) return 1;
        if (!memcmp(tag, "HDYN", 4)) {
            if (region || size != 16) return 1;
            uint64_t start = rd64(tag + 6), bytes = rd64(tag + 14);
            if (start > n || bytes > n - start || bytes < 4) return 1;
            region = d + start;
            region_length = (size_t)bytes;
        }
        tag += 6 + size;
    }
    if (!region) return 0;
    end = region + region_length;
    unsigned found = 0;
    for (const uint8_t *tag = region; end - tag >= 4;) {
        if (!memcmp(tag, "ENDT", 4)) {
            *count = found;
            return tag + 4 != end;
        }
        if (end - tag < 6) return 1;
        const size_t size = rd16(tag + 4);
        const uint8_t *value = tag + 6;
        if (size > (size_t)(end - value)) return 1;
        if (!memcmp(tag, "DYNL", 4)) {
            if (found >= max || size < 2 || size > 4097 || memchr(value, 0, size) != value + size - 1) return 1;
            out[found++] = (const char *)value;
        }
        tag = value + size;
    }
    return 1;
}

static int find_pub_tag(const uint8_t *d, size_t n, uint64_t pub_off, uint64_t pub_size,
                        const char tag[4], const uint8_t **payload_out, uint16_t *len_out) {
    *payload_out = NULL;
    *len_out = 0;
    if (!d || pub_size < 8 || pub_off > n || pub_size > n - pub_off) return 0;
    const uint8_t *p = d + pub_off;
    const uint32_t blk_sz = rd32(p);
    if (blk_sz < 8 || blk_sz > pub_size) return 0;
    const uint8_t *q = p + 4, *e = p + blk_sz;
    while (e - q >= 4) {
        if (!memcmp(q, "ENDT", 4)) break;
        if (e - q < 6) return -1;
        const uint16_t tlen = (uint16_t)rd16(q + 4);
        const uint8_t *data = q + 6;
        if ((size_t)(e - data) < tlen) return -1;
        if (!memcmp(q, tag, 4)) {
            *payload_out = data;
            *len_out = tlen;
            return 1;
        }
        q = data + tlen;
    }
    return 0;
}

int rn_metallib_parse_func_constants(const uint8_t *d, size_t n, uint64_t pub_off, uint64_t pub_size,
                                     rn_mtl_func_const *out, unsigned max, unsigned *count) {
    if (count) *count = 0;
    const uint8_t *pl = NULL;
    uint16_t plen = 0;
    const int found = find_pub_tag(d, n, pub_off, pub_size, "CNST", &pl, &plen);
    if (found < 0) return 1;
    if (!found) return 0;
    if (plen < 2) return 2;
    const uint16_t cnt = (uint16_t)rd16(pl);
    size_t off = 2;
    unsigned filled = 0;
    for (uint16_t i = 0; i < cnt; i++) {
        if (off >= plen) return 2;
        const uint8_t *nul = memchr(pl + off, 0, plen - off);
        if (!nul) return 2;
        const char *name = (const char *)(pl + off);
        off = (size_t)(nul - pl) + 1;
        if (plen - off < 4) return 2;
        rn_mtl_func_const fc;
        fc.name = name;
        fc.data_type = pl[off];
        fc.index = (uint16_t)rd16(pl + off + 1);
        fc.required = pl[off + 3];
        off += 4;
        if (out && filled < max) out[filled] = fc;
        filled++;
    }
    if (off != plen) return 2;
    if (count) *count = filled;
    return 0;
}

int rn_metallib_parse_vertex_attributes(const uint8_t *d, size_t n, uint64_t pub_off, uint64_t pub_size,
                                        rn_mtl_vert_attr *out, unsigned max, unsigned *count) {
    if (count) *count = 0;
    const uint8_t *pl = NULL, *ty = NULL;
    uint16_t plen = 0, tylen = 0;
    const int found = find_pub_tag(d, n, pub_off, pub_size, "VATT", &pl, &plen);
    if (found < 0) return 1;
    if (!found) return 0;
    if (plen < 2) return 2;
    const int found_ty = find_pub_tag(d, n, pub_off, pub_size, "VATY", &ty, &tylen);
    const uint16_t cnt = (uint16_t)rd16(pl);
    if (found_ty < 0 || (found_ty && (tylen < 2 || rd16(ty) != cnt || tylen - 2 != cnt))) return 2;
    size_t off = 2;
    unsigned filled = 0;
    for (uint16_t i = 0; i < cnt; i++) {
        if (off >= plen) return 2;
        const uint8_t *nul = memchr(pl + off, 0, plen - off);
        if (!nul) return 2;
        const char *name = (const char *)(pl + off);
        off = (size_t)(nul - pl) + 1;
        if (plen - off < 2) return 2;
        rn_mtl_vert_attr va;
        va.name = name;
        va.attribute_index = pl[off];
        const uint8_t flags = pl[off + 1];
        va.active = (flags & 0x80u) != 0;
        va.patch_data = (flags & 0x01u) != 0;
        va.patch_control_point_data = (flags & 0x02u) != 0;
        va.data_type = found_ty ? ty[2 + i] : 0;
        off += 2;
        if (out && filled < max) out[filled] = va;
        filled++;
    }
    if (off != plen) return 2;
    if (count) *count = filled;
    return 0;
}
