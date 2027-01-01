// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Helemen7
#include <metal_stdlib>
using namespace metal;

// out[y * w + x] = the texel, as floats
kernel void read2d(texture2d<float> t [[texture(0)]], device float4 *out [[buffer(0)]], uint2 p [[thread_position_in_grid]]) {
    out[p.y * t.get_width() + p.x] = t.read(p);
}
kernel void readuint(texture2d<uint> t [[texture(0)]], device uint4 *out [[buffer(0)]], uint2 p [[thread_position_in_grid]]) {
    out[p.y * t.get_width() + p.x] = t.read(p);
}
// every texel: (x, y, x + y, 255) / 255
kernel void pattern(texture2d<float, access::write> t [[texture(0)]], uint2 p [[thread_position_in_grid]]) {
    t.write(float4(p.x, p.y, p.x + p.y, 255) / 255.0, p);
}
kernel void invert(texture2d<float, access::read_write> t [[texture(0)]], uint2 p [[thread_position_in_grid]]) {
    t.write(1.0 - t.read(p), p);
}
// one sample per thread, at the coordinate and level of `where`
kernel void sampleat(texture2d<float> t [[texture(0)]], sampler s [[sampler(0)]], constant float4 *where_ [[buffer(1)]], device float4 *out [[buffer(0)]],
                     uint i [[thread_position_in_grid]]) {
    out[i] = t.sample(s, where_[i].xy, level(where_[i].z));
}
kernel void sampleconstexpr(texture2d<float> t [[texture(0)]], device float4 *out [[buffer(0)]], uint i [[thread_position_in_grid]]) {
    constexpr sampler s(filter::nearest, address::repeat);
    out[i] = t.sample(s, float2(1.25, 0.25), level(0));
}
kernel void compare(depth2d<float> t [[texture(0)]], sampler s [[sampler(0)]], device float *out [[buffer(0)]], uint i [[thread_position_in_grid]]) {
    out[i] = t.sample_compare(s, float2(0.5), i == 0 ? 0.25 : 0.75);
}
// types: each writes its first texel's value per thread
kernel void kinds(texture1d<float> a [[texture(0)]], texture1d_array<float> b [[texture(1)]], texture2d_array<float> c [[texture(2)]], texture3d<float> d [[texture(3)]],
                  texturecube<float> e [[texture(4)]], texturecube_array<float> f [[texture(5)]], texture_buffer<float> g [[texture(6)]],
                  texture2d_ms<float> m [[texture(7)]], device float *out [[buffer(0)]], uint i [[thread_position_in_grid]]) {
    out[0] = a.read(3u).x;
    out[1] = b.read(3u, 1u).x;
    out[2] = c.read(uint2(1, 2), 2u).x;
    out[3] = d.read(uint3(1, 2, 3)).x;
    out[4] = e.read(uint2(1, 2), 4u).x;
    out[5] = f.read(uint2(1, 2), 4u, 1u).x;
    out[6] = g.read(7u).x;
    out[7] = m.get_num_samples();
}
struct Args {
    texture2d<float> t;
    sampler s;
    device uint *b;
};
kernel void arguments(constant Args &a [[buffer(0)]], device float4 *out [[buffer(1)]], uint i [[thread_position_in_grid]]) {
    out[i] = a.t.sample(a.s, float2(0.75, 0.25), level(0)) + float4(a.b[0]) ;
}
kernel void twice(device uint *v [[buffer(0)]], uint i [[thread_position_in_grid]]) { v[i] = v[i] * 2 + 1; }
