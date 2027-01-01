// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Helemen7
// The kernels of surface_siblings_test.m.
#include <metal_stdlib>
using namespace metal;
kernel void fillc(texture2d<float, access::write> o [[texture(0)]], constant uint4 &r [[buffer(0)]], constant float4 &c [[buffer(1)]], uint2 p [[thread_position_in_grid]]) { if (p.x >= r.x && p.x < r.z) o.write(c, p); }
kernel void readc(texture2d<float> t [[texture(0)]], device uint *o [[buffer(0)]], uint2 p [[thread_position_in_grid]]) { o[p.y * 256 + p.x] = pack_float_to_unorm4x8(t.read(p).bgra); }
