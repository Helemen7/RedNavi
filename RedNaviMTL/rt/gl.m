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
    void *(*memory)(const char *bytes, size_t length, const char *name);
    int (*parse)(void *context, void *memory, void **module, char **message);      // takes the memory over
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
        rn_llvm.memory = dlsym(ll, "LLVMCreateMemoryBufferWithMemoryRangeCopy"); rn_llvm.parse = dlsym(ll, "LLVMParseIRInContext");      // for the size of points alone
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

// ---- the size of points (glPointSize)
// The renderer makes a variant of a function for each state it draws in (newFunctionWithPluginData:) and leaves that state to the driver as the function's pluginData. For a vertex
// function it is (from AppleMetalOpenGLRenderer's buildPipelineStateDescriptor and setRenderProgramUniforms, macOS 26.7.5): at 8 flags, bit 4 for points and bit 9 for those whose
// size is not the program's; at 0x7c the number of state values; at 0x7e the vectors of the default uniform block; from 0x80 one word for each value, its kind in the low 4 bits,
// above them its byte offset in vertex buffer 0 behind that block. Kind 0 is the point size. Answers its byte offset, or one of these.
enum { RN_NO_POINTS = -1, RN_PROGRAM_SIZE = -2 };
static long rn_gl_point_size_at(NSData *state) {
    const uint8_t *b = state.bytes;
    uint32_t flags, item;
    uint16_t n, vectors;
    if (state.length < 0x80) return RN_NO_POINTS;
    memcpy(&flags, b + 8, 4); memcpy(&n, b + 0x7c, 2); memcpy(&vectors, b + 0x7e, 2);
    if (!(flags & 1u << 9)) return flags & 1u << 4 ? RN_PROGRAM_SIZE : RN_NO_POINTS;
    if (state.length < 0x80 + 4ul * n) return RN_NO_POINTS;
    for (uint32_t i = 0; i < n; i++) {
        memcpy(&item, b + 0x80 + 4 * i, 4);
        if (!(item & 15)) return vectors * 16l + (item >> 4);
    }
    return RN_NO_POINTS;
}
static NSArray<NSString *> *rn_match(NSString *text, NSString *pattern) {      // the groups of the only match
    NSRegularExpression *r = [NSRegularExpression regularExpressionWithPattern:pattern options:NSRegularExpressionAnchorsMatchLines error:nil];
    NSArray<NSTextCheckingResult *> *all = [r matchesInString:text options:0 range:NSMakeRange(0, text.length)];
    if (all.count != 1) return nil;
    NSMutableArray *groups = [NSMutableArray new];
    for (NSUInteger i = 0; i < all[0].numberOfRanges; i++) [groups addObject:[all[0] rangeAtIndex:i].location != NSNotFound ? [text substringWithRange:[all[0] rangeAtIndex:i]] : @""];
    return groups;
}
static NSArray<NSString *> *rn_list(NSString *s) { return s.length ? [s componentsSeparatedByString:@", "] : @[]; }
// The text of a vertex function's module with the float at byte `at` of vertex buffer 0 as its point size, also where the function writes one itself. For RN_PROGRAM_SIZE a function
// that writes none gets the size 1: OpenGL leaves that size undefined, but WebRender draws such points, and the runtime would drop them. The code generator's modules have one shape
// (RN_GL_DUMP): a function that returns a structure of its outputs at one place, a node that lists the outputs in the same order and one that lists the arguments, buffer 0 among them.
// nil for another shape.
static NSString *rn_sized_text(NSString *text, long at) {
    NSArray<NSString *> *function = rn_match(text, @"^define \\{ ([^{}]+) \\} (@\\S+?)\\((.*)\\) (#\\d+ )?\\{$"), *back = rn_match(text, @"^  ret \\{ ([^{}]+) \\} (%\\S+)$"),
                        *entry = rn_match(text, @"^!air\\.vertex = !\\{!(\\d+)\\}$"),
                        *uniforms = rn_match(text, @"^!\\d+ = metadata !\\{i32 (\\d+), metadata !\"air\\.buffer\",.* metadata !\"air\\.location_index\", i32 0, .*$");
    if (!function || !back || !entry || ![function[1] isEqualToString:back[1]]) return nil;
    NSArray<NSString *> *node = rn_match(text, [NSString stringWithFormat:@"^!%@ = metadata !\\{.*\\)\\* @\\S+, metadata !(\\d+), metadata !(\\d+)\\}$", entry[1]]);
    NSArray<NSString *> *outputs = node ? rn_match(text, [NSString stringWithFormat:@"^!%@ = metadata !\\{(.*)\\}$", node[1]]) : nil, *own = rn_match(text, @"^!(\\d+) = metadata !\\{metadata !\"air\\.point_size\".*$");
    NSArray<NSString *> *types = rn_list(function[1]), *names = rn_list(outputs[1]), *arguments = rn_list(function[3]);
    if (own && at < 0) return text;
    const NSUInteger buffer = uniforms ? (NSUInteger)uniforms[1].integerValue : NSNotFound, held = own ? [names indexOfObject:[@"metadata !" stringByAppendingString:own[1]]] : types.count;
    if (!outputs || names.count != types.count || held == NSNotFound || (at >= 0 && (buffer >= arguments.count || ![arguments[buffer] hasSuffix:@" addrspace(2)*"]))) return nil;
    NSString *result = own ? [NSString stringWithFormat:@"{ %@ }", function[1]] : [NSString stringWithFormat:@"{ %@, float }", function[1]], *whole = @"undef";
    NSMutableString *end = at < 0 ? [NSMutableString new] : [NSMutableString stringWithFormat:@"  %%rn.floats = bitcast %@ %%%lu to float addrspace(2)*\n  %%rn.at = getelementptr float addrspace(2)* %%rn.floats, i64 %ld\n"
                                                              "  %%rn.size = load float addrspace(2)* %%rn.at\n", arguments[buffer], (unsigned long)buffer, at / 4];
    for (NSUInteger i = 0; i < types.count + !own; i++) {
        NSString *value = at < 0 ? @"float 1.0" : @"float %rn.size";
        if (i != held) {
            [end appendFormat:@"  %%rn.out%lu = extractvalue { %@ } %@, %lu\n", (unsigned long)i, function[1], back[2], (unsigned long)i];
            value = [NSString stringWithFormat:@"%@ %%rn.out%lu", types[i], (unsigned long)i];
        }
        [end appendFormat:@"  %%rn.all%lu = insertvalue %@ %@, %@, %lu\n", (unsigned long)i, result, whole, value, (unsigned long)i];
        whole = [NSString stringWithFormat:@"%%rn.all%lu", (unsigned long)i];
    }
    [end appendFormat:@"  ret %@ %@", result, whole];
    NSMutableString *out = [text mutableCopy];
    void (^put)(NSString *, NSString *) = ^(NSString *line, NSString *instead) { [out replaceOccurrencesOfString:line withString:instead options:0 range:NSMakeRange(0, out.length)]; };
    put(back[0], end);
    if (own) return out;
    NSRegularExpression *numbered = [NSRegularExpression regularExpressionWithPattern:@"^!\\d+ = " options:NSRegularExpressionAnchorsMatchLines error:nil];
    const unsigned long nodes = [numbered numberOfMatchesInString:text options:0 range:NSMakeRange(0, text.length)];      // numbered from 0 without a gap
    put(function[0], [NSString stringWithFormat:@"define %@ %@(%@) %@{", result, function[2], function[3], function[4]]);
    put(node[0], [NSString stringWithFormat:@"!%@ = metadata !{%@ (%@)* %@, metadata !%@, metadata !%@}", entry[1], result, function[3], function[2], node[1], node[2]]);
    put(outputs[0], [NSString stringWithFormat:@"!%@ = metadata !{%@, metadata !%lu}", node[1], outputs[1], nodes]);
    [out appendFormat:@"\n!%lu = metadata !{metadata !\"air.point_size\", metadata !\"air.arg_type_name\", metadata !\"float\"}\n", nodes];
    return out;
}
// The module with its point size in `context`, in place of `module`, which it frees; `module` itself with the reason logged where that fails.
static void *rn_gl_sized(void *context, void *module, long at) {
    char *text = rn_llvm.memory && rn_llvm.parse ? rn_llvm.print(module) : NULL, *why = NULL;
    NSString *sized = text ? rn_sized_text(@(text), at) : nil;
    const BOOL draws = !text || !strstr(text, "\ndefine void ");      // a function for transform feedback alone has no outputs
    void *other = NULL;
    if (text) rn_llvm.message_free(text);
    if (sized && !rn_llvm.parse(context, rn_llvm.memory(sized.UTF8String, strlen(sized.UTF8String), "points"), &other, &why)) { rn_llvm.module_free(module); return other; }
    if (draws) rn_log("OpenGL: a vertex function cannot take glPointSize (%s)", why ?: "a module of another shape");
    if (why) rn_llvm.message_free(why);
    return module;
}

// The AIR of the request a GL function holds, made for `state` (above, or nil); nil with the reason logged. The renderer asks for the same functions with every change of pipeline state.
NSData *rn_gl_bitcode(NSData *request, NSData *state) {
    static NSCache<NSData *, NSData *> *kept;
    static dispatch_once_t once;
    dispatch_once(&once, ^{ kept = [NSCache new]; });
    const long size = rn_gl_point_size_at(state);
    NSMutableData *key = [request mutableCopy];
    [key appendBytes:&size length:sizeof size];
    NSData *bitcode = key ? [kept objectForKey:key] : nil;
    if (bitcode) return bitcode;
    if (request.length < 4 || !rn_llvm_load()) { rn_log("OpenGL function: no request, or libGLVMPlugin and libLLVMContainer are not usable"); return nil; }
    static dispatch_once_t first;
    dispatch_once(&first, ^{ rn_committed = [NSHashTable weakObjectsHashTable]; });
    static os_unfair_lock lock = OS_UNFAIR_LOCK_INIT;      // the code generator is not known to be reentrant
    os_unfair_lock_lock(&lock);
    void *context = rn_llvm.context_new();
    void *module = rn_llvm.generate(context, request.bytes, (uint32_t)request.length);
    if (module && size != RN_NO_POINTS) module = rn_gl_sized(context, module, size);
    if (module) { rn_gl_dump(module); bitcode = rn_bitcode_of(module); rn_llvm.module_free(module); }
    rn_llvm.context_free(context);
    os_unfair_lock_unlock(&lock);
    if (bitcode) [kept setObject:bitcode forKey:key];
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
