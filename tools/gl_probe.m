// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Helemen7

// OpenGL probe (docs/OPENGL_PLAN.md): lists the CGL renderers, opens a 3.2 core profile context on each of them (or only on the one whose
// renderer ID is given), compiles a vertex and a fragment shader, draws one triangle and one instanced quad pair into an off-screen
// framebuffer with alpha blending (what a terminal such as Kitty does), reads the pixels back and checks them.
//
//     clang -O1 -fobjc-arc -framework OpenGL -framework CoreFoundation tools/gl_probe.m -Wno-deprecated-declarations -o gl_probe
//     ./gl_probe            all renderers
//     ./gl_probe 0x...      only the renderer with this CGL renderer ID
//
// Exit status 0 when every context that could be created drew the right pixels. A renderer that cannot make a context is reported and
// skipped; it is not a failure of the others.
#import <Foundation/Foundation.h>
#include <OpenGL/OpenGL.h>
#include <OpenGL/gl3.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char *kVS =
    "#version 330 core\n"
    "layout(location=0) in vec2 pos;\n"
    "layout(location=1) in vec4 col;\n"
    "layout(location=2) in vec2 off;\n"
    "out vec4 vcol;\n"
    "void main(){ vcol = col; gl_Position = vec4(pos + off, 0.0, 1.0); }\n";
static const char *kFS =
    "#version 330 core\n"
    "in vec4 vcol;\n"
    "out vec4 frag;\n"
    "void main(){ frag = vcol; }\n";

static GLuint compile(GLenum type, const char *src) {
    GLuint s = glCreateShader(type);
    glShaderSource(s, 1, &src, NULL);
    glCompileShader(s);
    GLint ok = 0;
    glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[1024];
        glGetShaderInfoLog(s, sizeof(log), NULL, log);
        printf("  shader compile failed: %s\n", log);
        return 0;
    }
    return s;
}

// Further state a GL program sets: clip space z in [-w, w] with a depth test, the colour logic operation, flat shading from the last vertex, a restart index, a uniform block
// with a texture, and a multisampled resolve. Returns how many are wrong.
static int features(void) {
    static const char *vs = "#version 330 core\nlayout(location=0) in vec3 p; layout(location=1) in vec4 c; flat out vec4 v; out vec2 uv;\n"
        "layout(std140) uniform V { vec4 shift; };\n"
        "void main(){ v = c; uv = p.xy * 0.5 + 0.5; gl_Position = vec4(p, 1.0) + shift; }\n";
    static const char *fsFlat = "#version 330 core\nflat in vec4 v; out vec4 o; void main(){ o = v; }\n";
    static const char *fsTex = "#version 330 core\nflat in vec4 v; in vec2 uv; out vec4 o; uniform sampler2D t; layout(std140) uniform U { vec4 tint; }; layout(std140) uniform W { vec4 more; }; uniform float half_;\n"
        "void main(){ o = texture(t, uv) * tint * more * half_; }\n";
    int bad = 0;
    GLuint programs[2];
    const char *fragments[2] = {fsFlat, fsTex};
    for (int i = 0; i < 2; i++) {
        GLuint v = compile(GL_VERTEX_SHADER, vs), f = compile(GL_FRAGMENT_SHADER, fragments[i]);
        programs[i] = glCreateProgram();
        glAttachShader(programs[i], v); glAttachShader(programs[i], f); glLinkProgram(programs[i]);
    }
    GLuint fbo, rb, depth, vao, vbo, ibo, tex, ubo;
    glGenFramebuffers(1, &fbo); glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    glGenRenderbuffers(1, &rb); glBindRenderbuffer(GL_RENDERBUFFER, rb); glRenderbufferStorage(GL_RENDERBUFFER, GL_RGBA8, 16, 16);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, rb);
    glGenRenderbuffers(1, &depth); glBindRenderbuffer(GL_RENDERBUFFER, depth); glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH_COMPONENT32F, 16, 16);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, depth);
    glGenVertexArrays(1, &vao); glBindVertexArray(vao);
    glGenBuffers(1, &vbo); glBindBuffer(GL_ARRAY_BUFFER, vbo);
    glEnableVertexAttribArray(0); glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 7 * 4, 0);
    glEnableVertexAttribArray(1); glVertexAttribPointer(1, 4, GL_FLOAT, GL_FALSE, 7 * 4, (void *)12);
    glViewport(0, 0, 16, 16);
    glDisable(GL_BLEND);
    // one triangle over the whole target at depth z, its last vertex's colour c
    void (^cover)(float, float, float, float) = ^(float z, float r, float g, float b) {
        const float d[21] = {-1, -1, z, 0.5f, 0.5f, 0.5f, 1,  3, -1, z, 0.5f, 0.5f, 0.5f, 1,  -1, 3, z, r, g, b, 1};
        glBufferData(GL_ARRAY_BUFFER, sizeof d, d, GL_STATIC_DRAW);
        glDrawArrays(GL_TRIANGLES, 0, 3);
    };
    int (^is)(const char *, int, int, int) = ^int(const char *what, int r, int g, int b) {
        uint8_t p[4] = {0};
        glReadPixels(8, 8, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, p);
        const int wrong = abs(p[0] - r) + abs(p[1] - g) + abs(p[2] - b) > 6;
        const GLenum e = glGetError();
        printf("  %-28s %3d %3d %3d, want %3d %3d %3d%s%s\n", what, p[0], p[1], p[2], r, g, b, wrong ? "  BAD" : "", e ? "  (GL error)" : "");
        return wrong || e;
    };
    // the vertex shader's block, at binding 2: nothing is shifted
    const float none[4] = {0}, one[4] = {1, 1, 1, 1};
    GLuint vubo, wubo;
    glGenBuffers(1, &vubo); glBindBuffer(GL_UNIFORM_BUFFER, vubo); glBufferData(GL_UNIFORM_BUFFER, sizeof none, none, GL_STATIC_DRAW);
    glGenBuffers(1, &wubo); glBindBuffer(GL_UNIFORM_BUFFER, wubo); glBufferData(GL_UNIFORM_BUFFER, sizeof one, one, GL_STATIC_DRAW);
    glBindBufferBase(GL_UNIFORM_BUFFER, 2, vubo);
    glBindBufferBase(GL_UNIFORM_BUFFER, 1, wubo);
    for (int i = 0; i < 2; i++) glUniformBlockBinding(programs[i], glGetUniformBlockIndex(programs[i], "V"), 2);
    glUseProgram(programs[0]);
    glClearColor(0, 0, 0, 1); glClearDepth(1); glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
    cover(-0.5f, 0, 1, 0);
    bad += is("flat colour, z = -0.5", 0, 255, 0);
    glEnable(GL_DEPTH_TEST); glDepthFunc(GL_LESS); glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
    cover(-0.5f, 0, 1, 0); cover(0.0f, 1, 0, 0);
    bad += is("depth, z -0.5 before 0", 0, 255, 0);
    glDisable(GL_DEPTH_TEST);
    glClear(GL_COLOR_BUFFER_BIT); cover(0, 1, 1, 0);
    glEnable(GL_COLOR_LOGIC_OP); glLogicOp(GL_XOR); cover(0, 0, 1, 1); glDisable(GL_COLOR_LOGIC_OP);
    bad += is("logic op xor", 255, 0, 255);
    // a strip cut by the restart index 9: without the restart the middle of the target would be covered
    {
        const float d[] = {-1, -1, 0, 1, 0, 0, 1,  -0.9f, -1, 0, 1, 0, 0, 1,  -1, -0.9f, 0, 1, 0, 0, 1,  1, 1, 0, 1, 0, 0, 1,  0.9f, 1, 0, 1, 0, 0, 1,  1, 0.9f, 0, 1, 0, 0, 1};
        const uint32_t index[] = {0, 1, 2, 9, 3, 4, 5};
        glGenBuffers(1, &ibo); glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, ibo); glBufferData(GL_ELEMENT_ARRAY_BUFFER, sizeof index, index, GL_STATIC_DRAW);
        glBufferData(GL_ARRAY_BUFFER, sizeof d, d, GL_STATIC_DRAW);
        glClear(GL_COLOR_BUFFER_BIT);
        glEnable(GL_PRIMITIVE_RESTART); glPrimitiveRestartIndex(9);
        glDrawElements(GL_TRIANGLE_STRIP, 7, GL_UNSIGNED_INT, 0);
        glDisable(GL_PRIMITIVE_RESTART);
        bad += is("primitive restart index", 0, 0, 0);
    }
    const uint8_t white[16] = {200, 100, 50, 255, 200, 100, 50, 255, 200, 100, 50, 255, 200, 100, 50, 255};
    glGenTextures(1, &tex); glBindTexture(GL_TEXTURE_2D, tex);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 2, 2, 0, GL_RGBA, GL_UNSIGNED_BYTE, white);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST); glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    const float tint[4] = {1, 1, 1, 1};
    glGenBuffers(1, &ubo); glBindBuffer(GL_UNIFORM_BUFFER, ubo); glBufferData(GL_UNIFORM_BUFFER, sizeof tint, tint, GL_STATIC_DRAW);
    glBindBufferBase(GL_UNIFORM_BUFFER, 0, ubo);
    glUseProgram(programs[1]);
    glUniformBlockBinding(programs[1], glGetUniformBlockIndex(programs[1], "U"), 0);
    glUniformBlockBinding(programs[1], glGetUniformBlockIndex(programs[1], "W"), 1);
    glUniform1i(glGetUniformLocation(programs[1], "t"), 0);
    glUniform1f(glGetUniformLocation(programs[1], "half_"), 0.5f);
    cover(0, 0, 0, 0);
    bad += is("texture, uniforms, block", 100, 50, 25);
    // four samples, resolved by a blit
    GLuint msfb, msrb;
    glGenFramebuffers(1, &msfb); glBindFramebuffer(GL_FRAMEBUFFER, msfb);
    glGenRenderbuffers(1, &msrb); glBindRenderbuffer(GL_RENDERBUFFER, msrb); glRenderbufferStorageMultisample(GL_RENDERBUFFER, 4, GL_RGBA8, 16, 16);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, msrb);
    glUseProgram(programs[0]); cover(0, 0, 1, 1);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, msfb); glBindFramebuffer(GL_DRAW_FRAMEBUFFER, fbo);
    glBlitFramebuffer(0, 0, 16, 16, 0, 0, 16, 16, GL_COLOR_BUFFER_BIT, GL_NEAREST);
    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    bad += is("4 samples, resolved", 0, 255, 255);
    return bad;
}

// Returns 0 when the pixels are right, 1 when not, 2 when the context could not be made.
static int probeOne(CGLRendererInfoObj info, int idx, int W, int H) {
    GLint rid = 0, accel = 0, vram = 0, online = 0;
    CGLDescribeRenderer(info, idx, kCGLRPRendererID, &rid);
    CGLDescribeRenderer(info, idx, kCGLRPAccelerated, &accel);
    CGLDescribeRenderer(info, idx, kCGLRPVideoMemoryMegabytes, &vram);
    CGLDescribeRenderer(info, idx, kCGLRPOnline, &online);
    printf("renderer %d: id 0x%08x accelerated %d online %d vram %d MB\n", idx, rid, accel, online, vram);

    CGLPixelFormatAttribute attrs[] = {kCGLPFAOpenGLProfile, (CGLPixelFormatAttribute)kCGLOGLPVersion_3_2_Core, kCGLPFARendererID, (CGLPixelFormatAttribute)rid,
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
    printf("  GL_VENDOR   %s\n  GL_RENDERER %s\n  GL_VERSION  %s\n  GLSL        %s\n", glGetString(GL_VENDOR), glGetString(GL_RENDERER), glGetString(GL_VERSION),
           glGetString(GL_SHADING_LANGUAGE_VERSION));

    int result = 1;
    GLuint fbo = 0, tex = 0, vao = 0, vbo[2] = {0, 0}, prog = 0;
    glGenFramebuffers(1, &fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    glGenTextures(1, &tex);
    glBindTexture(GL_TEXTURE_2D, tex);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, W, H, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
    GLenum fs = glCheckFramebufferStatus(GL_FRAMEBUFFER);
    if (fs != GL_FRAMEBUFFER_COMPLETE) { printf("  framebuffer incomplete: 0x%x\n", fs); goto done; }

    GLuint v = compile(GL_VERTEX_SHADER, kVS), f = compile(GL_FRAGMENT_SHADER, kFS);
    if (!v || !f) goto done;
    prog = glCreateProgram();
    glAttachShader(prog, v);
    glAttachShader(prog, f);
    glLinkProgram(prog);
    GLint ok = 0;
    glGetProgramiv(prog, GL_LINK_STATUS, &ok);
    if (!ok) { printf("  link failed\n"); goto done; }

    // Quad of two triangles, 0.5 wide, centred on the instance offset; per-vertex colour is red with alpha 0.5, blended over a blue clear.
    // Instance 0 at (-0.5, 0), instance 1 at (0.5, 0).
    float pos[12] = {-0.25f, -0.5f, 0.25f, -0.5f, 0.25f, 0.5f, -0.25f, -0.5f, 0.25f, 0.5f, -0.25f, 0.5f};
    float col[24];
    for (int i = 0; i < 6; i++) { col[i * 4] = 1; col[i * 4 + 1] = 0; col[i * 4 + 2] = 0; col[i * 4 + 3] = 0.5f; }
    float off[4] = {-0.5f, 0.0f, 0.5f, 0.0f};
    GLuint vbos[3];
    glGenVertexArrays(1, &vao);
    glBindVertexArray(vao);
    glGenBuffers(3, vbos);
    glBindBuffer(GL_ARRAY_BUFFER, vbos[0]); glBufferData(GL_ARRAY_BUFFER, sizeof(pos), pos, GL_STATIC_DRAW);
    glEnableVertexAttribArray(0); glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, 0);
    glBindBuffer(GL_ARRAY_BUFFER, vbos[1]); glBufferData(GL_ARRAY_BUFFER, sizeof(col), col, GL_STATIC_DRAW);
    glEnableVertexAttribArray(1); glVertexAttribPointer(1, 4, GL_FLOAT, GL_FALSE, 0, 0);
    glBindBuffer(GL_ARRAY_BUFFER, vbos[2]); glBufferData(GL_ARRAY_BUFFER, sizeof(off), off, GL_STATIC_DRAW);
    glEnableVertexAttribArray(2); glVertexAttribPointer(2, 2, GL_FLOAT, GL_FALSE, 0, 0); glVertexAttribDivisor(2, 1);

    glViewport(0, 0, W, H);
    glClearColor(0, 0, 1, 1);
    glClear(GL_COLOR_BUFFER_BIT);
    glEnable(GL_BLEND);
    glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    glUseProgram(prog);
    glDrawArraysInstanced(GL_TRIANGLES, 0, 6, 2);
    glFinish();

    uint8_t *px = malloc((size_t)W * H * 4);
    glReadPixels(0, 0, W, H, GL_RGBA, GL_UNSIGNED_BYTE, px);
    GLenum ge = glGetError();
    if (ge) printf("  glGetError 0x%x\n", ge);
    // Inside a quad: red 0.5 over blue = (128, 0, 128). Outside: (0, 0, 255). Quad 0 covers x in [0.25, 0.75] of the width, quad 1 [0.75, 1.0] and beyond? No:
    // the quads are 0.5 wide in NDC, centred at -0.5 and 0.5, so they cover NDC x in [-0.75, -0.25] and [0.25, 0.75].
    struct { float x, y; int r, g, b; } want[] = {
        {-0.5f, 0.0f, 128, 0, 128}, {0.5f, 0.0f, 128, 0, 128}, {0.0f, 0.0f, 0, 0, 255}, {-0.9f, 0.0f, 0, 0, 255}, {0.5f, 0.8f, 0, 0, 255}};
    int bad = 0;
    for (size_t i = 0; i < sizeof(want) / sizeof(want[0]); i++) {
        int x = (int)((want[i].x * 0.5f + 0.5f) * W), y = (int)((want[i].y * 0.5f + 0.5f) * H);
        uint8_t *p = px + ((size_t)y * W + x) * 4;
        int d = abs(p[0] - want[i].r) + abs(p[1] - want[i].g) + abs(p[2] - want[i].b);
        printf("  pixel (%3d,%3d) = %3d %3d %3d, want %3d %3d %3d%s\n", x, y, p[0], p[1], p[2], want[i].r, want[i].g, want[i].b, d > 6 ? "  BAD" : "");
        if (d > 6) bad++;
    }
    free(px);
    bad += features();
    result = bad ? 1 : 0;
    printf("  %s\n", result ? "FAIL" : "PASS");
done:
    CGLSetCurrentContext(NULL);
    CGLDestroyContext(ctx);
    return result;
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
            int r = probeOne(info, i, 64, 64);
            if (r == 1) fail++;
            if (r != 2) made++;
        }
        CGLDestroyRendererInfo(info);
        printf("%d context(s) made, %d failed\n", made, fail);
        return (fail || !made) ? 1 : 0;
    }
}
