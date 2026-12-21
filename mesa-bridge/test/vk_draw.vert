#version 450
// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Helemen7

void main() {
    // upper-left half of the target: (-1,-1) (1,-1) (-1,1)
    vec2 p[3] = vec2[3](vec2(-1.0, -1.0), vec2(1.0, -1.0), vec2(-1.0, 1.0));
    gl_Position = vec4(p[gl_VertexIndex], 0.0, 1.0);
}
