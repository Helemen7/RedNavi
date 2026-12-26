// SPDX-License-Identifier: GPL-3.0-only
// Kernels of tools/rt_compute_test.m.
#include <metal_stdlib>
using namespace metal;
constant int times [[function_constant(3)]];
constant int offset [[function_constant(4)]];
kernel void affine(device const int *in [[buffer(0)]], device int *out [[buffer(1)]], constant int &seed [[buffer(2)]], uint i [[thread_position_in_grid]]) {
    out[i] = in[i] * times + offset + seed;
}
