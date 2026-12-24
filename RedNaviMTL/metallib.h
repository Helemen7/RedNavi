// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors

// Reader for the container format of .metallib files (what the Metal compiler tools write and -[MTLDevice newLibraryWithData:error:] takes). The layout below was read off
// the metallib files that ship in macOS (e.g. /System/Library/ScreenCaptureKitMetal/.../default.metallib), not from a specification, so it is checked against every function
// it finds: the bitcode must start with LLVM's magic. Header (little endian): "MTLB", then at 0x10 the file size, at 0x18 offset and at 0x20 size of the function list, at 0x28/0x30 public
// metadata, at 0x38/0x40 private metadata, at 0x48/0x50 the bitcode section. The function list is a u32 count and that many entries (the size at 0x20 counts the bytes after the count), each a u32 size (counted from the size
// field itself) and tags: 4 characters, u16 length, data; "ENDT" ends the entry with no length. Tags used: NAME (C string), TYPE (u8: 0 vertex, 1 fragment, 2 kernel, checked against the function names of the system libraries),
// OFFT (three u64: offsets into the public metadata, private metadata and bitcode sections), MDSZ (u64: size of the function's bitcode).
#pragma once
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    const char *name;                // NUL-terminated NAME in the caller-owned container
    uint8_t type;                    // 0 vertex, 1 fragment, 2 kernel, 4 visible, 5 extern, 6 intersection, 7 mesh, 8 object
    uint8_t patch_type;              // 0 none, 1 triangle, 2 quad (from TESS tag)
    int8_t patch_control_point_count;// -1 when unspecified, else 1..32 (from TESS tag)
    uint64_t bitcode_off;            // from the start of the file
    uint64_t bitcode_size;
    uint64_t pub_off;                // public metadata entry offset from start of file (0 when absent)
    uint64_t pub_size;               // public metadata entry size in bytes (0 when absent)
} rn_mtl_func;

typedef struct {
    const char *name;                // NUL-terminated constant name in the container
    uint8_t data_type;               // MTLDataType
    uint16_t index;                  // [[function_constant(index)]]
    uint8_t required;                // nonzero when the constant has no default / is required
} rn_mtl_func_const;

typedef struct {
    const char *name;                // NUL-terminated attribute name in the container
    uint8_t attribute_index;         // [[attribute(index)]]
    uint8_t data_type;               // MTLDataType (from VATY; 0 if absent)
    uint8_t active;                  // nonzero when active
    uint8_t patch_data;              // nonzero when patchData
    uint8_t patch_control_point_data;// nonzero when patchControlPointData
} rn_mtl_vert_attr;

// 0 on success; count receives the number of functions found (at most max are stored).
int rn_metallib_parse(const uint8_t *d, size_t n, rn_mtl_func *out, unsigned max, unsigned *count);
// Get the plain metallib or the AIR slice of a universal container without copying.
int rn_metallib_air_slice(const uint8_t *d, size_t n, size_t *offset, size_t *length);
// Read the HDYN dependency install names from a metallib slice. They point into d.
int rn_metallib_dependencies(const uint8_t *d, size_t n, const char **out, unsigned max, unsigned *count);
// Parse CNST public metadata for one function. Returns 0 on success (count may be 0 if none).
int rn_metallib_parse_func_constants(const uint8_t *d, size_t n, uint64_t pub_off, uint64_t pub_size,
                                     rn_mtl_func_const *out, unsigned max, unsigned *count);
// Parse VATT/VATY public metadata for one function. Returns 0 on success (count may be 0 if none).
int rn_metallib_parse_vertex_attributes(const uint8_t *d, size_t n, uint64_t pub_off, uint64_t pub_size,
                                        rn_mtl_vert_attr *out, unsigned max, unsigned *count);

#ifdef __cplusplus
}
#endif
