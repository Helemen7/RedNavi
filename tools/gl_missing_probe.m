// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 vv1raq and RedNavi contributors

// Probes for the remaining OpenGL gaps in issue #79: fixed-function point size, geometry shaders, and transform feedback.
// Runs on one CGL renderer (or the one given by renderer ID), like gl_probe.m.
//
//     clang -O1 -fobjc-arc -framework OpenGL -framework CoreFoundation tools/gl_missing_probe.m -Wno-deprecated-declarations -o gl_missing_probe
//     ./gl_missing_probe
//     ./gl_missing_probe 0x...
//
// Exit status 0 when every context that could be created passes the checks that apply. A renderer that cannot make a 3.2 core
// context is reported and skipped.
#import <Foundation/Foundation.h>
#include <OpenGL/OpenGL.h>
#include <OpenGL/gl3.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static GLuint compile(GLenum type, const char *src, const char *name) {
    GLuint s = glCreateShader(type);
    glShaderSource(s, 1, &src, NULL);
    glCompileShader(s);
    GLint ok = 0;
    glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[1024];
        glGetShaderInfoLog(s, sizeof(log), NULL, log);
        printf("  %s compile failed: %s\n", name, log);
        glDeleteShader(s);
        return 0;
    }
    return s;
}

static GLuint linkProgram(GLuint prog, const char *name) {
    glLinkProgram(prog);
    GLint ok = 0;
    glGetProgramiv(prog, GL_LINK_STATUS, &ok);
    if (!ok) {
        char log[1024];
        glGetProgramInfoLog(prog, sizeof(log), NULL, log);
        printf("  %s link failed: %s\n", name, log);
        return 0;
    }
    return prog;
}

static int readPixel(int x, int y, int W, int H, uint8_t out[4]) {
    if (x < 0 || y < 0 || x >= W || y >= H) return 0;
    glReadPixels(x, y, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, out);
    return 1;
}

// Fixed-function point size: glPointSize() must apply when the vertex shader does not write gl_PointSize and
// GL_PROGRAM_POINT_SIZE is disabled (core profile default).
static int probe_point_size(void) {
    static const char *vs =
        "#version 330 core\n"
        "layout(location=0) in vec2 pos;\n"
        "void main(){ gl_Position = vec4(pos, 0.0, 1.0); }\n";
    static const char *fs =
        "#version 330 core\n"
        "out vec4 frag;\n"
        "void main(){ frag = vec4(1.0, 0.0, 0.0, 1.0); }\n";

    GLuint v = compile(GL_VERTEX_SHADER, vs, "point vs");
    GLuint f = compile(GL_FRAGMENT_SHADER, fs, "point fs");
    if (!v || !f) { if (v) glDeleteShader(v); if (f) glDeleteShader(f); return 1; }
    GLuint prog = glCreateProgram();
    glAttachShader(prog, v); glAttachShader(prog, f);
    glDeleteShader(v); glDeleteShader(f);
    if (!linkProgram(prog, "point program")) { glDeleteProgram(prog); return 1; }

    const int W = 64, H = 64;
    GLuint fbo = 0, tex = 0, vao = 0, vbo = 0;
    glGenFramebuffers(1, &fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    glGenTextures(1, &tex);
    glBindTexture(GL_TEXTURE_2D, tex);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, W, H, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
    if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
        printf("  point size: framebuffer incomplete\n");
        glDeleteProgram(prog);
        return 1;
    }
    glViewport(0, 0, W, H);
    glDisable(GL_PROGRAM_POINT_SIZE);
    glDisable(GL_BLEND);
    glDisable(GL_DEPTH_TEST);

    glGenVertexArrays(1, &vao); glBindVertexArray(vao);
    glGenBuffers(1, &vbo); glBindBuffer(GL_ARRAY_BUFFER, vbo);
    const float pt[2] = {0.0f, 0.0f};
    glBufferData(GL_ARRAY_BUFFER, sizeof(pt), pt, GL_STATIC_DRAW);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, 0);

    glUseProgram(prog);
    glClearColor(0, 0, 0, 1);
    glClear(GL_COLOR_BUFFER_BIT);
    glPointSize(8.0f);
    glDrawArrays(GL_POINTS, 0, 1);
    glFinish();

    uint8_t *px = malloc((size_t)W * H * 4);
    glReadPixels(0, 0, W, H, GL_RGBA, GL_UNSIGNED_BYTE, px);
    int lit = 0;
    for (int y = H / 2 - 6; y <= H / 2 + 6; y++)
        for (int x = W / 2 - 6; x <= W / 2 + 6; x++) {
            uint8_t *p = px + ((size_t)y * W + x) * 4;
            if (p[0] > 128) lit++;
        }
    uint8_t center[4] = {0}, edge[4] = {0};
    readPixel(W / 2, H / 2, W, H, center);
    readPixel(W / 2 + 3, H / 2, W, H, edge);
    GLenum err = glGetError();
    printf("  point size 8.0: lit pixels in 13x13 around center = %d, center=(%u,%u,%u), +3px=(%u,%u,%u)%s\n",
           lit, center[0], center[1], center[2], edge[0], edge[1], edge[2], err ? " (GL error)" : "");
    free(px);
    glDeleteBuffers(1, &vbo); glDeleteVertexArrays(1, &vao);
    glDeleteTextures(1, &tex); glDeleteFramebuffers(1, &fbo);
    glDeleteProgram(prog);

    // Expect a roughly 8x8 point: center and +3px lit, and many more than 1 pixel total.
    const int ok = (lit >= 40 && center[0] > 128 && edge[0] > 128 && !err);
    printf("  point size: %s\n", ok ? "PASS" : "FAIL (needs setPointSize wired through runtime)");
    return ok ? 0 : 1;
}

// Geometry shader (core in 3.2): the GS must run. It moves the triangle to the left half and passes a colour to the fragment shader.
static int probe_geometry_shader(void) {
    static const char *vs =
        "#version 330 core\n"
        "layout(location=0) in vec2 pos;\n"
        "void main(){ gl_Position = vec4(pos, 0.0, 1.0); }\n";
    static const char *gs =
        "#version 330 core\n"
        "layout(triangles) in;\n"
        "layout(triangle_strip, max_vertices=3) out;\n"
        "out vec3 c;\n"
        "void main(){\n"
        "  for(int i = 0; i < 3; i++) {\n"
        "    vec4 p = gl_in[i].gl_Position;\n"
        "    gl_Position = vec4(p.x * 0.5 - 0.5, p.y, p.z, p.w);\n"
        "    c = vec3(0.0, 1.0, 0.0);\n"
        "    EmitVertex();\n"
        "  }\n"
        "  EndPrimitive();\n"
        "}\n";
    static const char *fs =
        "#version 330 core\n"
        "in vec3 c;\n"
        "out vec4 frag;\n"
        "void main(){ frag = vec4(c, 1.0); }\n";

    GLuint v = compile(GL_VERTEX_SHADER, vs, "gs vs");
    GLuint g = compile(GL_GEOMETRY_SHADER, gs, "gs");
    GLuint f = compile(GL_FRAGMENT_SHADER, fs, "gs fs");
    if (!v || !g || !f) { if (v) glDeleteShader(v); if (g) glDeleteShader(g); if (f) glDeleteShader(f); return 1; }
    GLuint prog = glCreateProgram();
    glAttachShader(prog, v); glAttachShader(prog, g); glAttachShader(prog, f);
    glDeleteShader(v); glDeleteShader(g); glDeleteShader(f);
    if (!linkProgram(prog, "geometry program")) { glDeleteProgram(prog); return 1; }

    const int W = 64, H = 64;
    GLuint fbo = 0, tex = 0, vao = 0, vbo = 0;
    glGenFramebuffers(1, &fbo); glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    glGenTextures(1, &tex); glBindTexture(GL_TEXTURE_2D, tex);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, W, H, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
    if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) { printf("  geometry shader: framebuffer incomplete\n"); glDeleteProgram(prog); return 1; }
    glViewport(0, 0, W, H);
    glDisable(GL_BLEND); glDisable(GL_DEPTH_TEST);

    const float tri[6] = {-1.0f, -1.0f, 3.0f, -1.0f, -1.0f, 3.0f};
    glGenVertexArrays(1, &vao); glBindVertexArray(vao);
    glGenBuffers(1, &vbo); glBindBuffer(GL_ARRAY_BUFFER, vbo);
    glBufferData(GL_ARRAY_BUFFER, sizeof(tri), tri, GL_STATIC_DRAW);
    glEnableVertexAttribArray(0); glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, 0);

    glUseProgram(prog);
    glClearColor(0, 0, 0, 1); glClear(GL_COLOR_BUFFER_BIT);
    glDrawArrays(GL_TRIANGLES, 0, 3);
    glFinish();

    uint8_t left[4] = {0}, right[4] = {0};
    readPixel(W / 4, H / 2, W, H, left);
    readPixel(3 * W / 4, H / 2, W, H, right);
    GLenum err = glGetError();
    printf("  geometry shader: left=(%u,%u,%u) right=(%u,%u,%u)%s\n", left[0], left[1], left[2], right[0], right[1], right[2], err ? " (GL error)" : "");
    const int ok = (left[1] > 128 && left[0] < 32 && right[1] < 32 && !err);
    printf("  geometry shader: %s\n", ok ? "PASS" : "FAIL (not supported / not wired)");
    glDeleteBuffers(1, &vbo); glDeleteVertexArrays(1, &vao);
    glDeleteTextures(1, &tex); glDeleteFramebuffers(1, &fbo);
    glDeleteProgram(prog);
    return ok ? 0 : 1;
}

// Transform feedback (core in 3.0/3.2): capture a vertex varying into a buffer.
static int probe_transform_feedback(void) {
    static const char *vs =
        "#version 330 core\n"
        "layout(location=0) in float v;\n"
        "out float outv;\n"
        "void main(){ outv = v * 2.0 + 1.0; gl_Position = vec4(v, 0.0, 0.0, 1.0); }\n";
    static const char *fs =
        "#version 330 core\n"
        "out vec4 frag;\n"
        "void main(){ frag = vec4(0.0); }\n";

    GLuint v = compile(GL_VERTEX_SHADER, vs, "xfb vs");
    GLuint f = compile(GL_FRAGMENT_SHADER, fs, "xfb fs");
    if (!v || !f) { if (v) glDeleteShader(v); if (f) glDeleteShader(f); return 1; }
    GLuint prog = glCreateProgram();
    glAttachShader(prog, v); glAttachShader(prog, f);
    glDeleteShader(v); glDeleteShader(f);
    const char *varyings[] = {"outv"};
    glTransformFeedbackVaryings(prog, 1, varyings, GL_INTERLEAVED_ATTRIBS);
    if (!linkProgram(prog, "xfb program")) { glDeleteProgram(prog); return 1; }

    const int W = 16, H = 16;
    GLuint fbo = 0, tex = 0;
    glGenFramebuffers(1, &fbo); glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    glGenTextures(1, &tex); glBindTexture(GL_TEXTURE_2D, tex);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, W, H, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
    if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
        printf("  transform feedback: framebuffer incomplete\n");
        glDeleteProgram(prog);
        return 1;
    }
    glViewport(0, 0, W, H);

    const float input[4] = {1.0f, 2.0f, 3.0f, 4.0f};
    const float want[4] = {3.0f, 5.0f, 7.0f, 9.0f};
    GLuint vao = 0, vbo = 0, tbo = 0;
    glGenVertexArrays(1, &vao); glBindVertexArray(vao);
    glGenBuffers(1, &vbo); glBindBuffer(GL_ARRAY_BUFFER, vbo);
    glBufferData(GL_ARRAY_BUFFER, sizeof(input), input, GL_STATIC_DRAW);
    glEnableVertexAttribArray(0); glVertexAttribPointer(0, 1, GL_FLOAT, GL_FALSE, 0, 0);

    glGenBuffers(1, &tbo);
    glBindBuffer(GL_TRANSFORM_FEEDBACK_BUFFER, tbo);
    glBufferData(GL_TRANSFORM_FEEDBACK_BUFFER, sizeof(float) * 4, NULL, GL_STATIC_READ);

    glEnable(GL_RASTERIZER_DISCARD);
    glUseProgram(prog);
    glBindBufferBase(GL_TRANSFORM_FEEDBACK_BUFFER, 0, tbo);
    glBeginTransformFeedback(GL_POINTS);
    glDrawArrays(GL_POINTS, 0, 4);
    glEndTransformFeedback();
    glDisable(GL_RASTERIZER_DISCARD);
    glFinish();

    float got[4] = {0};
    glGetBufferSubData(GL_TRANSFORM_FEEDBACK_BUFFER, 0, sizeof(got), got);
    GLenum err = glGetError();
    int bad = 0;
    for (int i = 0; i < 4; i++) if (got[i] < want[i] - 0.01f || got[i] > want[i] + 0.01f) bad++;
    printf("  transform feedback: got [%.1f %.1f %.1f %.1f], want [%.1f %.1f %.1f %.1f]%s\n",
           got[0], got[1], got[2], got[3], want[0], want[1], want[2], want[3], err ? " (GL error)" : "");
    const int ok = (!bad && !err);
    printf("  transform feedback: %s\n", ok ? "PASS" : "FAIL (not supported / not wired)");

    glDeleteBuffers(1, &tbo); glDeleteBuffers(1, &vbo); glDeleteVertexArrays(1, &vao);
    glDeleteTextures(1, &tex); glDeleteFramebuffers(1, &fbo);
    glDeleteProgram(prog);
    return ok ? 0 : 1;
}

static int probeOne(CGLRendererInfoObj info, int idx) {
    GLint rid = 0, accel = 0, vram = 0, online = 0;
    CGLDescribeRenderer(info, idx, kCGLRPRendererID, &rid);
    CGLDescribeRenderer(info, idx, kCGLRPAccelerated, &accel);
    CGLDescribeRenderer(info, idx, kCGLRPVideoMemoryMegabytes, &vram);
    CGLDescribeRenderer(info, idx, kCGLRPOnline, &online);
    printf("renderer %d: id 0x%08x accelerated %d online %d vram %d MB\n", idx, rid, accel, online, vram);

    CGLPixelFormatAttribute attrs[] = {kCGLPFAOpenGLProfile, (CGLPixelFormatAttribute)kCGLOGLPVersion_3_2_Core,
                                       kCGLPFARendererID, (CGLPixelFormatAttribute)rid,
                                       kCGLPFAAccelerated, kCGLPFAAllowOfflineRenderers, (CGLPixelFormatAttribute)0};
    CGLPixelFormatObj pf = NULL;
    GLint npf = 0;
    CGLError e = CGLChoosePixelFormat(attrs, &pf, &npf);
    if (e || !pf) { printf("  no 3.2 core pixel format: %s\n", CGLErrorString(e)); return 2; }
    CGLContextObj ctx = NULL;
    e = CGLCreateContext(pf, NULL, &ctx);
    CGLDestroyPixelFormat(pf);
    if (e || !ctx) { printf("  context failed: %s\n", CGLErrorString(e)); return 2; }
    CGLSetCurrentContext(ctx);
    printf("  GL_VENDOR   %s\n  GL_RENDERER %s\n  GL_VERSION  %s\n  GLSL        %s\n",
           glGetString(GL_VENDOR), glGetString(GL_RENDERER), glGetString(GL_VERSION), glGetString(GL_SHADING_LANGUAGE_VERSION));

    int bad = 0;
    bad += probe_point_size();
    bad += probe_geometry_shader();
    bad += probe_transform_feedback();

    CGLSetCurrentContext(NULL);
    CGLDestroyContext(ctx);
    printf("  %s\n", bad ? "FAIL" : "PASS");
    return bad ? 1 : 0;
}

int main(int argc, char **argv) {
    @autoreleasepool {
        GLint want = argc > 1 ? (GLint)strtoul(argv[1], NULL, 0) : 0;
        CGLRendererInfoObj info = NULL;
        GLint n = 0;
        CGLError e = CGLQueryRendererInfo(0xffffffff, &info, &n);
        if (e) { printf("CGLQueryRendererInfo: %s\n", CGLErrorString(e)); return 3; }
        printf("%d renderer(s)\n", n);
        int fail = 0, made = 0;
        for (int i = 0; i < n; i++) {
            GLint rid = 0;
            CGLDescribeRenderer(info, i, kCGLRPRendererID, &rid);
            if (want && rid != want) continue;
            int r = probeOne(info, i);
            if (r == 1) fail++;
            if (r != 2) made++;
        }
        CGLDestroyRendererInfo(info);
        printf("%d context(s) made, %d failed\n", made, fail);
        return (fail || !made) ? 1 : 0;
    }
}
