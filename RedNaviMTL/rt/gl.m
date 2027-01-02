// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Helemen7

// OpenGL: AppleMetalOpenGLRenderer draws through Metal (docs/OPENGL_PLAN.md). Its functions come from newFunctionWithGLCoreIR:, which Metal's base class answers with a
// function whose bitcodeData (bitcodeType 1) is the request the GL front end left, not AIR. Apple's libGLVMPlugin makes an AIR module of it (oglCodeGenServiceGenerateIR, the
// entry MTLCompiler uses).
#import "rt.h"
#include <dlfcn.h>
#include <mach-o/dyld.h>
#include <mach-o/loader.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <os/lock.h>

static struct {
    void *(*generate)(void *context, const void *request, uint32_t length);
    void *(*context_new)(void);
    void (*context_free)(void *);
    void (*module_free)(void *);
    char *(*print)(void *module);
    void (*message_free)(char *);
    int (*write_fd)(void *module, int fd, int should_close, int unbuffered);
} rn_llvm;

static BOOL rn_llvm_load(void) {
    static BOOL ok;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        void *gl = dlopen("/System/Library/Frameworks/OpenGL.framework/Versions/A/Libraries/libGLVMPlugin.dylib", RTLD_NOW | RTLD_LOCAL);
        void *ll = dlopen("/System/Library/PrivateFrameworks/GPUCompiler.framework/Versions/A/Libraries/libLLVMContainer.dylib", RTLD_NOW | RTLD_LOCAL);
        if (!gl || !ll) return;
        rn_llvm.generate = dlsym(gl, "oglCodeGenServiceGenerateIR");
        rn_llvm.context_new = dlsym(ll, "LLVMContextCreate"); rn_llvm.context_free = dlsym(ll, "LLVMContextDispose"); rn_llvm.module_free = dlsym(ll, "LLVMDisposeModule");
        rn_llvm.print = dlsym(ll, "LLVMPrintModuleToString"); rn_llvm.message_free = dlsym(ll, "LLVMDisposeMessage");
        rn_llvm.write_fd = dlsym(ll, "LLVMWriteBitcodeToFD");
        ok = rn_llvm.generate && rn_llvm.context_new && rn_llvm.context_free && rn_llvm.module_free && rn_llvm.print && rn_llvm.message_free && rn_llvm.write_fd;
    });
    return ok;
}

// LLVM writes bitcode to a file descriptor only. It goes through a pipe: a browser's GPU process runs in a sandbox that lets it make no file.
static NSData *rn_bitcode_of(void *module) {
    int fds[2];
    if (pipe(fds)) return nil;
    NSMutableData *out = [NSMutableData data];
    const int from = fds[0];
    dispatch_group_t reader = dispatch_group_create();
    dispatch_group_async(reader, dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        uint8_t part[16384];
        for (ssize_t r; (r = read(from, part, sizeof part)) != 0;) {
            if (r > 0) [out appendBytes:part length:(NSUInteger)r];
            else if (errno != EINTR) break;
        }
    });
    const int failed = rn_llvm.write_fd(module, fds[1], 0, 0);
    close(fds[1]);
    dispatch_group_wait(reader, DISPATCH_TIME_FOREVER);
    close(from);
    return !failed && out.length ? out : nil;
}

// What the renderer calls an argument, which is how it finds it: a stage prefix (vs_, fs_), then tex_<n> and smp_<n> for GL texture slot n (the AIR index), uniform_buffer for the
// default uniform block (AIR buffer 0) and ubo_<k> for uniform block k, which the code generator puts at AIR buffer 18 + k in a vertex function (below it: the attribute streams)
// and at 2 + k in a fragment function (measured on macOS 15 with tools/gl_probe.m, 2026-12-26). The modules do not have these names, so the reflection gives them (reflect.m).
NSString *rn_gl_name(MTLFunctionType stage, MTLBindingType kind, NSUInteger index) {
    const BOOL vertex = stage == MTLFunctionTypeVertex;
    const NSUInteger blocks = vertex ? 18 : 2;
    NSString *what = kind == MTLBindingTypeTexture ? @"tex_%lu" : kind == MTLBindingTypeSampler ? @"smp_%lu" : index == 0 ? @"uniform_buffer" : index >= blocks ? @"ubo_%lu" : @"buffer%lu";
    if (kind == MTLBindingTypeBuffer && index >= blocks) index -= blocks;
    return [vertex ? @"vs_" : @"fs_" stringByAppendingFormat:what, (unsigned long)index];
}

// Debugging: the module as the code generator made it, to the folder RN_GL_DUMP names.
static void rn_gl_dump(void *module) {
    const char *dump = getenv("RN_GL_DUMP");
    char *text = dump ? rn_llvm.print(module) : NULL;
    if (!text) return;
    static _Atomic int n;
    [@(text) writeToFile:[NSString stringWithFormat:@"%s/gl%d.ll", dump, n++] atomically:NO encoding:NSUTF8StringEncoding error:nil];
    rn_llvm.message_free(text);
}

static NSHashTable<id<MTLCommandBuffer>> *rn_committed;      // for rn_gl_wait, below

// The AIR of the request a GL function holds; nil with the reason logged. The renderer asks for the same functions with every change of pipeline state.
NSData *rn_gl_bitcode(NSData *request) {
    static NSCache<NSData *, NSData *> *kept;
    static dispatch_once_t once;
    dispatch_once(&once, ^{ kept = [NSCache new]; });
    NSData *bitcode = [kept objectForKey:request];
    if (bitcode) return bitcode;
    if (request.length < 4 || !rn_llvm_load()) { rn_log("OpenGL function: no request, or libGLVMPlugin and libLLVMContainer are not usable"); return nil; }
    static dispatch_once_t first;
    dispatch_once(&first, ^{ rn_committed = [NSHashTable weakObjectsHashTable]; });
    static os_unfair_lock lock = OS_UNFAIR_LOCK_INIT;      // the code generator is not known to be reentrant
    os_unfair_lock_lock(&lock);
    void *context = rn_llvm.context_new();
    void *module = rn_llvm.generate(context, request.bytes, (uint32_t)request.length);
    if (module) { rn_gl_dump(module); bitcode = rn_bitcode_of(module); rn_llvm.module_free(module); }
    rn_llvm.context_free(context);
    os_unfair_lock_unlock(&lock);
    if (bitcode) [kept setObject:bitcode forKey:request];
    else rn_log("OpenGL function: the GL code generator failed (request of kind %u, %lu bytes)", *(const uint32_t *)request.bytes, (unsigned long)request.length);
    return bitcode;
}

// -[MTLTexture waitUntilComplete] is private and the renderer calls it before the CPU reads a texture. Textures do not know their command buffers here, so it waits for every
// command buffer committed by then; only a process that has made GL functions keeps the list.
void rn_gl_committed(id<MTLCommandBuffer> c) {
    if (!rn_committed) return;
    @synchronized (rn_committed) { [rn_committed addObject:c]; }
}
BOOL rn_gl_idle(void) {
    NSArray<id<MTLCommandBuffer>> *all = nil;
    if (rn_committed) @synchronized (rn_committed) { all = rn_committed.allObjects; }
    for (id<MTLCommandBuffer> c in all) if (c.status >= MTLCommandBufferStatusCommitted && c.status < MTLCommandBufferStatusCompleted) return NO;
    return YES;
}
void rn_gl_wait(void) {
    NSArray<id<MTLCommandBuffer>> *all = nil;
    if (rn_committed) @synchronized (rn_committed) { all = rn_committed.allObjects; }
    for (id<MTLCommandBuffer> c in all) if (c.status >= MTLCommandBufferStatusCommitted) [c waitUntilCompleted];
}

// glReadPixels from a framebuffer over an IOSurface does not come through Metal: GLEngine flushes, locks the surface with IOSurfaceLockPlane and copies from its pages
// (gleReadPixelFromIOSurface, macOS 26.7.5). It relies on the lock to wait for the card, and the lock knows nothing of the work of this plug-in, so the program got an older picture
// unless it called glFinish. A wait in every flush would cost the programs that read nothing back. So the pointer through which OpenGL's libraries call IOSurfaceLockPlane leads here,
// in this process only: who reads waits, for the last command buffer that used this surface. In the shared cache of macOS 26.7.5 GLEngine shares the pointer with GLRendererFloat,
// libGLProgrammability and OpenCL, and with nothing else.
typedef IOReturn (*RNLockPlane)(IOSurfaceRef, size_t, IOSurfaceLockOptions, uint32_t *);
static RNLockPlane rn_lock_plane;
static IOReturn rn_gl_lock_plane(IOSurfaceRef io, size_t plane, IOSurfaceLockOptions how, uint32_t *seed) {
    if (io && !(how & kIOSurfaceLockAvoidSync) && !rn_surface_settle(io, plane)) rn_gl_wait();
    return rn_lock_plane(io, plane, how, seed);
}
// Each stub of an image is `jmp *slot(%rip)`. The slots of an image in the shared cache are not in its own __got section, so they are found through the stubs.
static BOOL rn_redirect(const struct mach_header_64 *image, intptr_t slide, const void *from, const void *to) {
    BOOL done = NO;
    const struct load_command *c = (const void *)(image + 1);
    for (uint32_t i = 0; i < image->ncmds; i++, c = (const void *)((const uint8_t *)c + c->cmdsize)) {
        if (c->cmd != LC_SEGMENT_64) continue;
        const struct segment_command_64 *segment = (const void *)c;
        const struct section_64 *s = (const void *)(segment + 1);
        for (uint32_t k = 0; k < segment->nsects; k++) {
            if ((s[k].flags & SECTION_TYPE) != S_SYMBOL_STUBS || s[k].reserved2 != 6) continue;
            const uint8_t *stub = (const uint8_t *)(s[k].addr + slide);
            for (const uint8_t *end = stub + s[k].size; stub + 6 <= end; stub += 6) {
                int32_t away;
                memcpy(&away, stub + 2, sizeof away);
                const void *_Atomic *slot = (const void *_Atomic *)(stub + 6 + away);
                if (stub[0] != 0xff || stub[1] != 0x25 || *slot != from) continue;
                const mach_vm_address_t page = (mach_vm_address_t)slot & ~(mach_vm_address_t)(getpagesize() - 1);
                const kern_return_t r = mach_vm_protect(mach_task_self(), page, getpagesize(), FALSE, VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY);
                if (r) { rn_log("OpenGL: its pointer to IOSurfaceLockPlane cannot be written (%d)", r); continue; }
                *slot = to;
                mach_vm_protect(mach_task_self(), page, getpagesize(), FALSE, VM_PROT_READ);
                done = YES;
            }
        }
    }
    return done;
}
void rn_gl_reads_surfaces(void) {
    static _Atomic uint32_t seen;      // the images loaded when this looked last; UINT32_MAX: done
    const uint32_t images = _dyld_image_count(), before = seen;
    if (before == UINT32_MAX || before == images) return;
    static os_unfair_lock lock = OS_UNFAIR_LOCK_INIT;
    os_unfair_lock_lock(&lock);
    if (seen == before) {
        seen = images;
        for (uint32_t i = 0; i < images; i++) {
            const char *name = _dyld_get_image_name(i), *last = name ? strrchr(name, '/') : NULL;
            if (!last || strcmp(last, "/GLEngine")) continue;
            rn_lock_plane = (RNLockPlane)dlsym(RTLD_DEFAULT, "IOSurfaceLockPlane");
            const BOOL ok = rn_lock_plane && rn_redirect((const struct mach_header_64 *)_dyld_get_image_header(i), _dyld_get_image_vmaddr_slide(i), rn_lock_plane, rn_gl_lock_plane);
            rn_log(ok ? "OpenGL: a read of a surface waits for the card" : "OpenGL: IOSurfaceLockPlane was not found in GLEngine, so glReadPixels from a surface needs glFinish first");
            seen = UINT32_MAX;
            break;
        }
    }
    os_unfair_lock_unlock(&lock);
}
