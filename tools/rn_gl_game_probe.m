// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Helemen7

// A library to insert into an OpenGL game (DYLD_INSERT_LIBRARIES) to measure it without screen capture or accessibility permissions. It times every CGLFlushDrawable,
// saves the back buffer on request, sends mouse clicks and keys to the game's own window, and keeps the process off the network. Everything happens inside the process.
//
//   RN_PROBE_DIR=dir   required. Commands are read from dir/cmd (one per line, the file is removed once read):
//                        click X Y     X and Y from 0 to 1, from the top left corner of the window's contents
//                        key CODE      a virtual key code, down and up
//                        shot NAME     dir/NAME.ppm from the next frame's back buffer
//                        mark NAME     a line in dir/frames.txt, between the frames
//                        quit          terminate
//                      dir/frames.txt gets one line for each frame: time of the call (ns), time spent in it (ns).
//   RN_PROBE_TRACE=1   see below.
//   RN_PROBE_SWAP=n    sets the swap interval, for a diagnosis (0: flushes do not wait).
//   RN_PROBE_NET=1     leaves the network open (denied by default).
//   RN_PROBE_RETURN=a,b  hex offsets in the main executable of functions to be replaced by an immediate return (in a game, the one that ends a run).
//
//   clang -arch x86_64 -dynamiclib -fobjc-arc -O2 -framework AppKit -framework CoreVideo -framework Metal -framework OpenGL tools/rn_gl_game_probe.m -o rn_gl_game_probe.dylib && codesign -f -s - rn_gl_game_probe.dylib
#import <AppKit/AppKit.h>
#import <CoreVideo/CoreVideo.h>
#import <Metal/Metal.h>
#import <OpenGL/OpenGL.h>
#import <OpenGL/gl.h>
#include <mach-o/dyld.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <objc/runtime.h>
#include <os/lock.h>
#include <time.h>

extern int sandbox_init(const char *profile, uint64_t flags, char **errorbuf);

static const char *dir;
static FILE *frames;
static os_unfair_lock lock = OS_UNFAIR_LOCK_INIT;
static char shot[256];

static void rn_save(const char *name) {
    GLint v[4];
    glGetIntegerv(GL_VIEWPORT, v);
    const int w = v[0] + v[2], h = v[1] + v[3];
    uint8_t *p = w > 0 && h > 0 ? malloc((size_t)w * h * 3) : NULL;
    if (!p) return;
    GLint align;
    glGetIntegerv(GL_PACK_ALIGNMENT, &align);
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    glReadPixels(0, 0, w, h, GL_RGB, GL_UNSIGNED_BYTE, p);
    glPixelStorei(GL_PACK_ALIGNMENT, align);
    char path[1024];
    snprintf(path, sizeof path, "%s/%s.ppm", dir, name);
    FILE *f = fopen(path, "wb");
    if (f) {
        fprintf(f, "P6\n%d %d\n255\n", w, h);
        for (int y = h - 1; y >= 0; y--) fwrite(p + (size_t)y * w * 3, 3, w, f);
        fclose(f);
    }
    free(p);
}

// RN_PROBE_TRACE=1: also the display link's callbacks, the waits inside a flush and each command buffer's time on the GPU, as lines of the same file.
static uint64_t rn_now(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW); }
static int trace;
static void rn_timed(const char *class, const char *selector) {
    Class k = objc_getClass(class);
    SEL s = sel_registerName(selector);
    Method m = k ? class_getInstanceMethod(k, s) : NULL;
    if (!m) { fprintf(stderr, "rnprobe: no -[%s %s]\n", class, selector); return; }
    void (*was)(id, SEL) = (void (*)(id, SEL))method_getImplementation(m);
    method_setImplementation(m, imp_implementationWithBlock(^(id self) {
        const uint64_t a = rn_now();
        was(self, s);
        fprintf(frames, "wait %s %llu %llu\n", selector, a, rn_now() - a);
    }));
}
static void rn_trace_classes(void) {
    static int done;
    if (done || !objc_getClass("RedNaviMTLCommandBuffer")) return;
    done = 1;
    rn_timed("NSCGLSurface", "synchronize");
    rn_timed("RedNaviMTLCommandBuffer", "waitUntilScheduled");
    rn_timed("RedNaviMTLCommandBuffer", "waitUntilCompleted");
    SEL s = @selector(commit);
    Method m = class_getInstanceMethod(objc_getClass("RedNaviMTLCommandBuffer"), s);
    void (*was)(id, SEL) = (void (*)(id, SEL))method_getImplementation(m);
    method_setImplementation(m, imp_implementationWithBlock(^(id<MTLCommandBuffer> self) {
        const uint64_t a = rn_now();
        [self addCompletedHandler:^(id<MTLCommandBuffer> done_) {
            fprintf(frames, "gpu %llu %llu %llu %llu\n", a, (uint64_t)(done_.GPUStartTime * 1e9), (uint64_t)(done_.GPUEndTime * 1e9), rn_now());
        }];
        was(self, s);
    }));
}
static CVDisplayLinkOutputCallback link_callback;
static CVReturn rn_linked(CVDisplayLinkRef l, const CVTimeStamp *now, const CVTimeStamp *out, CVOptionFlags in, CVOptionFlags *o, void *user) {
    const uint64_t a = rn_now();
    const CVReturn r = link_callback(l, now, out, in, o, user);
    static mach_timebase_info_data_t t;
    if (!t.denom) mach_timebase_info(&t);
    fprintf(frames, "link %llu %llu %llu %llu\n", a, now->hostTime * t.numer / t.denom, out->hostTime * t.numer / t.denom, rn_now() - a);
    return r;
}
static CVReturn rn_set_callback(CVDisplayLinkRef l, CVDisplayLinkOutputCallback cb, void *user) {
    if (!trace) return CVDisplayLinkSetOutputCallback(l, cb, user);
    link_callback = cb;
    return CVDisplayLinkSetOutputCallback(l, rn_linked, user);
}

static CGLError rn_flush(CGLContextObj c) {
    if (trace) rn_trace_classes();
    static int swap = -2;
    if (swap == -2) swap = getenv("RN_PROBE_SWAP") ? atoi(getenv("RN_PROBE_SWAP")) : -1;
    if (swap >= 0) { const GLint v = swap; CGLSetParameter(c, kCGLCPSwapInterval, &v); }
    char name[sizeof shot];
    os_unfair_lock_lock(&lock);
    strlcpy(name, shot, sizeof name);
    shot[0] = 0;
    os_unfair_lock_unlock(&lock);
    if (name[0]) rn_save(name);
    const uint64_t a = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    const CGLError e = CGLFlushDrawable(c);
    const uint64_t b = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    if (frames) fprintf(frames, "%llu %llu\n", a, b - a);
    return e;
}
__attribute__((used, section("__DATA,__interpose"))) static const struct { const void *with, *what; } interpose[] = {
    {(const void *)rn_flush, (const void *)CGLFlushDrawable}, {(const void *)rn_set_callback, (const void *)CVDisplayLinkSetOutputCallback}};

static void rn_event(NSEvent *e) {
    if (e) [NSApp postEvent:e atStart:NO];
}
static void rn_click(double x, double y) {
    NSWindow *w = NSApp.mainWindow ?: NSApp.windows.firstObject;
    const NSSize s = w.contentView.bounds.size;
    const NSPoint p = NSMakePoint(x * s.width, (1 - y) * s.height);
    for (int up = 0; up < 2; up++)
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, up * 100 * NSEC_PER_MSEC), dispatch_get_main_queue(), ^{
            rn_event([NSEvent mouseEventWithType:up ? NSEventTypeLeftMouseUp : NSEventTypeLeftMouseDown location:p modifierFlags:0
                                       timestamp:NSProcessInfo.processInfo.systemUptime windowNumber:w.windowNumber context:nil eventNumber:0 clickCount:1 pressure:up ? 0 : 1]);
        });
}
static void rn_key(unsigned code) {
    NSWindow *w = NSApp.mainWindow ?: NSApp.windows.firstObject;
    NSString *chars = code == 53 ? @"\x1b" : code == 49 ? @" " : code == 123 ? @"\uF702" : code == 124 ? @"\uF703" : @"";
    for (int up = 0; up < 2; up++)
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, up * 60 * NSEC_PER_MSEC), dispatch_get_main_queue(), ^{
            rn_event([NSEvent keyEventWithType:up ? NSEventTypeKeyUp : NSEventTypeKeyDown location:NSZeroPoint modifierFlags:0 timestamp:NSProcessInfo.processInfo.systemUptime
                                  windowNumber:w.windowNumber context:nil characters:chars charactersIgnoringModifiers:chars isARepeat:NO keyCode:(unsigned short)code]);
        });
}

static void rn_commands(void) {
    char path[1024];
    snprintf(path, sizeof path, "%s/cmd", dir);
    FILE *f = fopen(path, "r");
    if (!f) return;
    char line[512], name[256];
    double x, y;
    unsigned code;
    while (fgets(line, sizeof line, f)) {
        if (sscanf(line, "click %lf %lf", &x, &y) == 2) rn_click(x, y);
        else if (sscanf(line, "key %u", &code) == 1) rn_key(code);
        else if (sscanf(line, "shot %255s", name) == 1) { os_unfair_lock_lock(&lock); strlcpy(shot, name, sizeof shot); os_unfair_lock_unlock(&lock); }
        else if (sscanf(line, "mark %255s", name) == 1) { if (frames) fprintf(frames, "mark %s %llu\n", name, clock_gettime_nsec_np(CLOCK_UPTIME_RAW)); }
        else if (!strncmp(line, "quit", 4)) [NSApp terminate:nil];
        fflush(stderr);
    }
    fclose(f);
    unlink(path);
    if (frames) fflush(frames);
}

// The replaced functions: a jump to here. What is known of the caller's object is logged once, its C++ class name from the type information before its virtual table.
static void rn_returned(void *self) {
    static int told;
    if (told || !self) return;
    told = 1;
    void **table = *(void ***)self;
    const char **type = table ? (const char **)table[-1] : NULL;
    fprintf(stderr, "rnprobe: replaced function called on a %s\n", type ? type[1] : "?");
}
static void rn_replace(const char *list) {
    const uintptr_t base = (uintptr_t)_dyld_get_image_header(0);
    for (char *end; list && *list; list = *end ? end + 1 : end) {
        const uintptr_t at = base + strtoul(list, &end, 16);
        if (end == list) return;
        uint8_t jump[14] = {0xff, 0x25, 0, 0, 0, 0};
        const void *to = (const void *)rn_returned;
        memcpy(jump + 6, &to, 8);
        if (*(const uint32_t *)at != 0xe5894855) { fprintf(stderr, "rnprobe: no function starts at +0x%lx\n", at - base); continue; }      // push rbp; mov rbp, rsp
        const vm_address_t page = at & ~(vm_address_t)0xfff;
        if (vm_protect(mach_task_self(), page, 0x2000, 0, VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY)) { fprintf(stderr, "rnprobe: cannot write the code\n"); continue; }
        memcpy((void *)at, jump, sizeof jump);
        vm_protect(mach_task_self(), page, 0x2000, 0, VM_PROT_READ | VM_PROT_EXECUTE);
        fprintf(stderr, "rnprobe: +0x%lx returns at once\n", at - base);
    }
}

__attribute__((constructor)) static void rn_probe(void) {
    dir = getenv("RN_PROBE_DIR");
    if (!dir) return;
    if (!getenv("RN_PROBE_NET")) {
        char *error = NULL;
        if (sandbox_init("(version 1)(allow default)(deny network*)", 0, &error)) { fprintf(stderr, "rnprobe: cannot close the network: %s\n", error); exit(1); }
    }
    rn_replace(getenv("RN_PROBE_RETURN"));
    trace = getenv("RN_PROBE_TRACE") != NULL;
    char path[1024];
    snprintf(path, sizeof path, "%s/frames.txt", dir);
    frames = fopen(path, "w");
    static dispatch_source_t timer;
    timer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, dispatch_get_main_queue());
    dispatch_source_set_timer(timer, DISPATCH_TIME_NOW, 100 * NSEC_PER_MSEC, NSEC_PER_MSEC);
    dispatch_source_set_event_handler(timer, ^{ rn_commands(); });
    dispatch_resume(timer);
}
