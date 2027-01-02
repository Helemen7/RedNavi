// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2027 Mateusz Bierowiec and RedNavi contributors

// OpenGL's reads of a picture the card has just drawn: glReadPixels from a framebuffer over an ordinary texture and over an IOSurface, straight after the drawing, after glFlush and
// after glFinish. Every read has to return the colour drawn last. Then the same drawing with glFlush and without any read, to see what a fix costs the programs that read nothing back.
//   clang -O1 -fobjc-arc -framework Foundation -framework OpenGL -framework IOSurface tools/gl_surface_read_test.m -o build/gl_surface_read_test && build/gl_surface_read_test [rounds]
#define GL_SILENCE_DEPRECATION
#include <OpenGL/OpenGL.h>
#include <OpenGL/gl3.h>
#include <OpenGL/CGLIOSurface.h>
#import <Foundation/Foundation.h>
#import <IOSurface/IOSurface.h>
#include <time.h>

enum { W = 2560, H = 1440, PART = 64 };
static double ms(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1e6; }
static uint8_t colour(int i) { return (uint8_t)((i * 7 + 10) % 250); }
static void draw(int i) { glClearColor(colour(i) / 255.f, 0, 0, 1); glClear(GL_COLOR_BUFFER_BIT); }

int main(int argc, char **argv) {
    const int rounds = argc > 1 ? atoi(argv[1]) : 200;
    CGLPixelFormatAttribute want[] = {kCGLPFAOpenGLProfile, (CGLPixelFormatAttribute)kCGLOGLPVersion_GL4_Core, kCGLPFAAccelerated, 0};
    CGLPixelFormatObj format; GLint n; CGLContextObj context;
    if (CGLChoosePixelFormat(want, &format, &n) || !format || CGLCreateContext(format, NULL, &context)) { puts("no OpenGL on the card"); return 2; }
    CGLSetCurrentContext(context);
    printf("%s\n", glGetString(GL_RENDERER));
    IOSurfaceRef surface = IOSurfaceCreate((__bridge CFDictionaryRef)@{(id)kIOSurfaceWidth: @(W), (id)kIOSurfaceHeight: @(H), (id)kIOSurfaceBytesPerElement: @4,
                                                                      (id)kIOSurfacePixelFormat: @((uint32_t)'BGRA')});
    GLuint texture[2], frame[2];
    glGenTextures(2, texture); glGenFramebuffers(2, frame);
    glBindTexture(GL_TEXTURE_2D, texture[0]);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, W, H, 0, GL_BGRA, GL_UNSIGNED_INT_8_8_8_8_REV, NULL);
    glBindTexture(GL_TEXTURE_RECTANGLE, texture[1]);
    if (CGLTexImageIOSurface2D(context, GL_TEXTURE_RECTANGLE, GL_RGBA, W, H, GL_BGRA, GL_UNSIGNED_INT_8_8_8_8_REV, surface, 0)) { puts("the IOSurface was refused"); return 2; }
    glViewport(0, 0, W, H);
    static uint8_t got[PART * PART * 4];
    int bad = 0;
    for (int over = 0; over < 2; over++) {
        glBindFramebuffer(GL_FRAMEBUFFER, frame[over]);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, over ? GL_TEXTURE_RECTANGLE : GL_TEXTURE_2D, texture[over], 0);
        if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) { puts("the framebuffer is not complete"); return 2; }
        for (int how = 0; how < 3; how++) for (int part = 1; part <= PART; part *= PART) {
            int old = 0; double all = 0;
            for (int i = 0; i < rounds; i++) {
                draw(i);
                if (how == 1) glFlush();
                if (how == 2) glFinish();
                memset(got, 255, sizeof got);
                const double from = ms();
                glReadPixels(W / 2, H / 2, part, part, GL_RGBA, GL_UNSIGNED_BYTE, got);
                all += ms() - from;
                int wrong = 0;
                for (int k = 0; k < part * part; k++) wrong += abs(got[4 * k] - colour(i)) > 1;
                old += wrong != 0;
            }
            bad += old;
            printf("%s  %-9s %-14s %2dx%-2d  %3d of %d wrong, %.3f ms a read\n", old ? "WRONG" : "ok   ", over ? "IOSurface" : "texture", how == 0 ? "read at once" : how == 1 ? "after glFlush" : "after glFinish",
                   part, part, old, rounds, all / rounds);
        }
        for (int finish = 0; finish < 2; finish++) {      // no read: what a flush costs, and for comparison a wait for the card
            glFinish();
            const int frames = rounds * 10;
            const double from = ms();
            for (int i = 0; i < frames; i++) { draw(i); if (finish) glFinish(); else glFlush(); }
            glFinish();
            printf("       %-9s no read, %-8s %6.0f frames/s\n", over ? "IOSurface" : "texture", finish ? "glFinish" : "glFlush", frames * 1e3 / (ms() - from));
        }
    }
    const GLenum error = glGetError();
    if (error) printf("OpenGL error %#x\n", error);
    printf(bad || error ? "FAILED\n" : "PASSED\n");
    return bad || error ? 1 : 0;
}
