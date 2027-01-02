// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2027 Mateusz Bierowiec and RedNavi contributors

// OpenGL's points: a point of glPointSize n covers n x n pixels, whether or not the vertex shader has a gl_PointSize.
//   clang -O1 -fobjc-arc -framework Foundation -framework OpenGL tools/gl_points_test.m -o build/gl_points_test && build/gl_points_test [cpu]
// With "cpu" on Apple's software renderer, which shows what the test itself expects.
#define GL_SILENCE_DEPRECATION
#include <OpenGL/OpenGL.h>
#include <OpenGL/CGLRenderers.h>
#include <OpenGL/gl3.h>
#import <Foundation/Foundation.h>

// From gl.h, which cannot be included beside gl3.h: the fixed functions of the second context.
extern void glVertexPointer(GLint, GLenum, GLsizei, const GLvoid *);
extern void glEnableClientState(GLenum);
extern void glColor4f(GLfloat, GLfloat, GLfloat, GLfloat);

enum { N = 256, TRIANGLE = 31 * 32 / 2 };
static int bad, cpu;
static uint8_t got[N * N * 4];
static int lit(int x0, int x1) {      // red pixels in the columns x0 to x1
    glReadPixels(0, 0, N, N, GL_RGBA, GL_UNSIGNED_BYTE, got);
    int n = 0;
    for (int y = 0; y < N; y++) for (int x = x0; x < x1; x++) n += got[4 * (y * N + x)] > 128;
    return n;
}
static void check(const char *what, int is, int want) {
    const GLenum error = glGetError();
    const int ok = is == want && !error;
    bad += !ok;
    printf("%s %-62s %5d pixels, want %5d%s\n", ok ? "ok   " : "WRONG", what, is, want, error ? ", OpenGL error" : "");
}
static GLuint shader(GLenum kind, const char *text) {
    GLuint s = glCreateShader(kind);
    glShaderSource(s, 1, &text, NULL);
    glCompileShader(s);
    GLint ok;
    glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) { char log[1000]; glGetShaderInfoLog(s, sizeof log, NULL, log); printf("shader: %s\n", log); exit(2); }
    return s;
}
static GLuint program(const char *vertex) {
    GLuint p = glCreateProgram();
    glAttachShader(p, shader(GL_VERTEX_SHADER, vertex));
    glAttachShader(p, shader(GL_FRAGMENT_SHADER, "#version 410 core\nin vec4 colour; out vec4 o; void main() { o = colour; }"));
    glLinkProgram(p);
    GLint ok;
    glGetProgramiv(p, GL_LINK_STATUS, &ok);
    if (!ok) { char log[1000]; glGetProgramInfoLog(p, sizeof log, NULL, log); printf("program: %s\n", log); exit(2); }
    return p;
}
static CGLContextObj context(int profile) {
    CGLPixelFormatAttribute want[] = {kCGLPFAOpenGLProfile, (CGLPixelFormatAttribute)profile, cpu ? kCGLPFARendererID : kCGLPFAAccelerated, cpu ? (CGLPixelFormatAttribute)kCGLRendererGenericFloatID : 0, 0};
    CGLPixelFormatObj format; GLint n; CGLContextObj c;
    if (CGLChoosePixelFormat(want, &format, &n) || !format || CGLCreateContext(format, NULL, &c)) { puts("no such OpenGL"); exit(2); }
    CGLSetCurrentContext(c);
    return c;
}
static void target(void) {
    GLuint t, f;
    glGenTextures(1, &t); glBindTexture(GL_TEXTURE_2D, t);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, N, N, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    glGenFramebuffers(1, &f); glBindFramebuffer(GL_FRAMEBUFFER, f);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, t, 0);
    if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) { puts("the framebuffer is not complete"); exit(2); }
    glViewport(0, 0, N, N);
}
static void clear(void) { glClearColor(0, 0, 0, 1); glClear(GL_COLOR_BUFFER_BIT); }

// Places in pixels: two points on corners of pixels, two on centres, a triangle of 31 * 32 / 2 pixels.
static const float places[] = {64, 128,  192, 128,  64.5f, 128.5f,  192.5f, 128.5f,  0, 0,  31.5f, 0,  0, 31.5f};
#define PLACE "gl_Position = vec4(at / 128.0 - 1.0, 0.0, 1.0);"

int main(int argc, char **argv) {
    cpu = argc > 1 && !strcmp(argv[1], "cpu");
    context(kCGLOGLPVersion_GL4_Core);
    printf("%s\n", glGetString(GL_RENDERER));
    target();
    GLuint array, buffer, elements;
    glGenVertexArrays(1, &array); glBindVertexArray(array);
    glGenBuffers(1, &buffer); glBindBuffer(GL_ARRAY_BUFFER, buffer);
    glBufferData(GL_ARRAY_BUFFER, sizeof places, places, GL_STATIC_DRAW);
    glEnableVertexAttribArray(0); glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, 0);
    const uint16_t order[] = {1, 0};
    glGenBuffers(1, &elements); glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, elements);
    glBufferData(GL_ELEMENT_ARRAY_BUFFER, sizeof order, order, GL_STATIC_DRAW);

    const GLuint plain = program("#version 410 core\nlayout(location = 0) in vec2 at; out vec4 colour; void main() { " PLACE " colour = vec4(1.0); }");
    const GLuint sized = program("#version 410 core\nlayout(location = 0) in vec2 at; out vec4 colour; void main() { " PLACE " gl_PointSize = 16.0; colour = vec4(1.0); }");
    char what[100];
    glUseProgram(plain);
    clear();
    glDrawArrays(GL_POINTS, 2, 1);
    check("no glPointSize at all", lit(0, N), 1);
    for (int n = 1; n <= 64; n = n < 4 ? n + 1 : n * 2) {      // an odd point lies on a pixel's centre, an even one on a corner
        clear();
        glPointSize(n);
        glDrawArrays(GL_POINTS, n & 1 ? 2 : 0, 1);
        snprintf(what, sizeof what, "glPointSize(%d)", n);
        check(what, lit(0, N), n * n);
    }
    clear();
    glPointSize(4); glDrawArrays(GL_POINTS, 0, 1);
    glPointSize(10); glDrawArrays(GL_POINTS, 1, 1);
    check("two sizes in one pass, the first", lit(0, 128), 16);
    check("two sizes in one pass, the second", lit(128, N), 100);
    clear();
    glPointSize(6); glDrawArrays(GL_POINTS, 0, 1); glDrawArrays(GL_TRIANGLES, 4, 3); glDrawArrays(GL_POINTS, 1, 1);
    check("a triangle of the same program between two points", lit(0, N), 36 + TRIANGLE + 36);
    clear();
    glDrawElements(GL_POINTS, 2, GL_UNSIGNED_SHORT, 0);
    check("glDrawElements", lit(0, N), 72);
    clear();
    glDrawArraysInstanced(GL_POINTS, 0, 2, 3);
    check("glDrawArraysInstanced", lit(0, N), 72);

    glUseProgram(sized);
    glEnable(GL_PROGRAM_POINT_SIZE);
    clear(); glDrawArrays(GL_POINTS, 0, 1);
    check("gl_PointSize = 16 with GL_PROGRAM_POINT_SIZE", lit(0, N), 256);
    glUseProgram(plain);
    clear(); glDrawArrays(GL_POINTS, 2, 1);
    check("drawn at all: GL_PROGRAM_POINT_SIZE without a gl_PointSize", lit(0, N) > 0, 1);      // of undefined size, and what WebRender does
    glUseProgram(sized);
    glDisable(GL_PROGRAM_POINT_SIZE);
    clear(); glDrawArrays(GL_POINTS, 0, 1);
    check("gl_PointSize = 16 without it, glPointSize(6)", lit(0, N), 36);

    // The program's own variables, in front of the size in the same buffer.
    const GLuint moved = program("#version 410 core\nlayout(location = 0) in vec2 at; out vec4 colour; uniform vec4 tint[5]; uniform float half_; void main() { gl_Position = vec4(at * half_ - 1.0, 0.0, 1.0); colour = tint[4]; }");
    glUseProgram(moved);
    glUniform4f(glGetUniformLocation(moved, "tint[4]"), 1, 1, 1, 1);
    glUniform1f(glGetUniformLocation(moved, "half_"), 1 / 128.f);
    clear(); glPointSize(12); glDrawArrays(GL_POINTS, 0, 1);
    check("a program with uniforms, glPointSize(12)", lit(0, N), 144);
    glPointSize(6);

    context(kCGLOGLPVersion_Legacy);      // fixed functions
    target();
    clear();
    glEnableClientState(0x8074 /* GL_VERTEX_ARRAY */);
    float normal[sizeof places / sizeof *places];
    for (size_t i = 0; i < sizeof places / sizeof *places; i++) normal[i] = places[i] / 128 - 1;
    glVertexPointer(2, GL_FLOAT, 0, normal);
    glColor4f(1, 1, 1, 1);
    glPointSize(6);
    glDrawArrays(GL_POINTS, 0, 1);
    check("OpenGL 2.1 without shaders, glPointSize(6)", lit(0, N), 36);
    printf(bad ? "%d WRONG\n" : "PASSED\n", bad);
    return bad != 0;
}
