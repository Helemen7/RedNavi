// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Helemen7
#include <metal_stdlib>
using namespace metal;

struct Rect { float4 r; float z; };      // x0, y0, x1, y1 in normalized device coordinates
struct Out { float4 pos [[position]]; float2 uv; };

static float2 corner(uint v) { return float2(v & 1, v >> 1); }

vertex Out rect_vs(uint v [[vertex_id]], constant Rect &u [[buffer(0)]]) {
    const float2 c = corner(v);
    return {float4(mix(u.r.xy, u.r.zw, c), u.z, 1), c};
}
fragment float4 color_fs(constant float4 &color [[buffer(0)]]) { return color; }

struct Two { float4 a [[color(0)]]; float4 b [[color(1)]]; };
fragment Two two_fs(constant float4 *c [[buffer(0)]]) { return {c[0], c[1]}; }

// Attributes from a vertex descriptor: position per vertex, offset and color per instance.
struct In { float2 pos [[attribute(0)]]; float2 offset [[attribute(1)]]; float4 color [[attribute(2)]]; };
struct Colored { float4 pos [[position]]; float4 color; };
vertex Colored attr_vs(In in [[stage_in]]) { return {float4(in.pos + in.offset, 0, 1), in.color}; }
fragment float4 varying_fs(Colored in [[stage_in]]) { return in.color; }

// Ids: the color says which instance and which base it was drawn with. Positions are pixels of a 64 x 64 target.
struct Point { float4 pos [[position]]; float size [[point_size]]; float4 color; };
vertex Point ids_vs(uint v [[vertex_id]], uint i [[instance_id]], uint bv [[base_vertex]], uint bi [[base_instance]], constant float2 *points [[buffer(0)]]) {
    const float2 p = (points[v] + float2(0, 8 * (i - bi))) / 32.0 - 1.0;
    return {float4(p.x, -p.y, 0, 1), 1, float4(v / 255.0, i / 255.0, bv / 255.0, bi / 255.0)};
}
fragment float4 point_fs(Point in [[stage_in]]) { return in.color; }

fragment float4 sample_fs(Out in [[stage_in]], texture2d<float> t [[texture(0)]], sampler s [[sampler(0)]]) {
    return t.sample(s, in.uv);
}
struct Sampled { float4 pos [[position]]; float4 color; };
vertex Sampled sample_vs(uint v [[vertex_id]], texture2d<float> t [[texture(1)]], sampler s [[sampler(1)]]) {
    return {float4(corner(v) * 2 - 1, 0, 1), t.sample(s, float2(0.5))};
}
fragment float4 sampled_fs(Sampled in [[stage_in]]) { return in.color; }

struct Layered { float4 pos [[position]]; uint layer [[render_target_array_index]]; float4 color; };
vertex Layered layer_vs(uint v [[vertex_id]], uint i [[instance_id]]) {
    return {float4(corner(v) * 2 - 1, 0, 1), i, float4((i + 1) * 40 / 255.0, 0, 0, 1)};
}
fragment float4 layer_fs(Layered in [[stage_in]]) { return in.color; }

struct Ports { float4 pos [[position]]; uint port [[viewport_array_index]]; };
vertex Ports port_vs(uint v [[vertex_id]], uint i [[instance_id]]) { return {float4(corner(v) * 2 - 1, 0, 1), i}; }

fragment void count_fs(Out in [[stage_in]], device atomic_uint *n [[buffer(0)]]) { atomic_fetch_add_explicit(n, 1, memory_order_relaxed); }
vertex void store_vs(uint v [[vertex_id]], device uint *out [[buffer(0)]]) { out[v] = v * 3 + 1; }

constant float red [[function_constant(0)]];
constant float scale [[function_constant(1)]];
constant bool extra [[function_constant(2)]];
vertex Out constant_vs(uint v [[vertex_id]]) {
    const float2 c = corner(v);
    return {float4((c * 2 - 1) * scale, 0, 1), c};
}
fragment float4 constant_fs() { return float4(red, extra ? 1 : 0, 0, 1); }

fragment float4 alpha_fs(constant float &a [[buffer(0)]]) { return float4(1, 0, 0, a); }

// The attachment's own value, read in the shader.
fragment float4 fetch_fs(float4 old [[color(0)]], constant float4 &add [[buffer(0)]]) { return old + add; }

struct Factors { float4 pos [[position]]; };
struct ControlPoint { float2 pos [[attribute(0)]]; };
struct Patch { patch_control_point<ControlPoint> points; };
[[patch(quad, 4)]] vertex Factors tess_vs(Patch p [[stage_in]], float2 at [[position_in_patch]]) {
    const float2 top = mix(p.points[0].pos, p.points[1].pos, at.x), bottom = mix(p.points[2].pos, p.points[3].pos, at.x);
    return {float4(mix(top, bottom, at.y), 0, 1)};
}

struct Nested { float2 a; uint b[3]; };
struct Uniforms { float4x4 m; float3 v; Nested n; uint count; };
vertex Out reflect_vs(uint v [[vertex_id]], constant Uniforms &uniforms [[buffer(2)]], device const float4 *positions [[buffer(3)]]) {
    return {uniforms.m * positions[v] + float4(uniforms.v, uniforms.n.a.x), float2(uniforms.count)};
}
fragment float4 reflect_fs(Out in [[stage_in]], texture2d<float> diffuse [[texture(4)]], sampler smooth [[sampler(5)]], constant float &gain [[buffer(1)]]) {
    return diffuse.sample(smooth, in.uv) * gain;
}
kernel void reflect_cs(device Uniforms *u [[buffer(0)]], texture2d<float, access::write> o [[texture(2)]], threadgroup float *scratch [[threadgroup(1)]],
                       uint i [[thread_position_in_grid]]) {
    scratch[0] = u[i].count;
    o.write(float4(scratch[0]), uint2(i, 0));
}
