// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Helemen7

// OpenGL: AppleMetalOpenGLRenderer draws through Metal (docs/OPENGL_PLAN.md). Its functions come from newFunctionWithGLCoreIR:, which Metal's base class answers with a
// function whose bitcodeData (bitcodeType 1) is the request the GL front end left, not AIR. Apple's libGLVMPlugin makes an AIR module of it (oglCodeGenServiceGenerateIR, the
// entry MTLCompiler uses). The module says it is written in "OpenGL GLSL", which upstream's translator does not take, so it goes through Apple's LLVM as text, with the
// language stated as Metal, and comes out as bitcode.
#import "rt.h"
#include <dlfcn.h>
#include <os/lock.h>

static struct {
    void *(*generate)(void *context, const void *request, uint32_t length);
    void *(*context_new)(void);
    void (*context_free)(void *);
    void (*module_free)(void *);
    char *(*print)(void *module);
    void (*message_free)(char *);
    void *(*buffer_new)(const char *bytes, size_t n, const char *name);
    int (*parse)(void *context, void *buffer, void **module, char **message);      // takes the buffer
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
        rn_llvm.buffer_new = dlsym(ll, "LLVMCreateMemoryBufferWithMemoryRangeCopy"); rn_llvm.parse = dlsym(ll, "LLVMParseIRInContext");
        rn_llvm.write_fd = dlsym(ll, "LLVMWriteBitcodeToFD");
        ok = rn_llvm.generate && rn_llvm.context_new && rn_llvm.context_free && rn_llvm.module_free && rn_llvm.print && rn_llvm.message_free && rn_llvm.buffer_new &&
             rn_llvm.parse && rn_llvm.write_fd;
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

static NSString *rn_match(NSString *line, NSString *pattern) {
    NSTextCheckingResult *m = [[NSRegularExpression regularExpressionWithPattern:pattern options:0 error:nil] firstMatchInString:line options:0 range:NSMakeRange(0, line.length)];
    return m ? [line substringWithRange:[m rangeAtIndex:1]] : nil;
}

// An argument's metadata node, as the reflection needs it. The renderer binds only what the reflection lists, and finds it by name: a stage prefix (vs_, fs_), then tex_<n>
// and smp_<n> for GL texture slot n (the AIR index), uniform_buffer for the default uniform block (AIR buffer 0) and ubo_<k> for uniform block k, which the code generator
// puts at AIR buffer 18 + k in a vertex function (below it: the attribute streams) and at 2 + k in a fragment function (measured on macOS 15 with tools/gl_probe.m, 2026-12-26).
// A buffer has no type name, which the reflection refuses.
static NSString *rn_argument(NSString *line, NSString *stage) {
    NSString *kind = rn_match(line, @"^![0-9]+ = metadata !\\{i32 [0-9]+, metadata !\"air\\.(buffer|texture|sampler|indirect_buffer)\"");
    NSString *index = kind ? rn_match(line, @"\"air\\.location_index\", i32 ([0-9]+)") : nil;
    if (!index) return line;
    const int n = index.intValue, blocks = [stage isEqualToString:@"vs_"] ? 18 : 2;
    NSString *name = [kind isEqualToString:@"texture"] ? [NSString stringWithFormat:@"tex_%d", n] : [kind isEqualToString:@"sampler"] ? [NSString stringWithFormat:@"smp_%d", n]
                   : n == 0 ? @"uniform_buffer" : n >= blocks ? [NSString stringWithFormat:@"ubo_%d", n - blocks] : [NSString stringWithFormat:@"buffer%d", n];
    NSString *body = [line substringToIndex:line.length - 1];       // without the closing brace
    body = [body stringByReplacingOccurrencesOfString:@", metadata !\"air\\.arg_name\", metadata !\"[^\"]*\"" withString:@"" options:NSRegularExpressionSearch range:NSMakeRange(0, body.length)];
    if ([kind isEqualToString:@"buffer"] && ![body containsString:@"\"air.arg_type_name\""])
        body = [body stringByAppendingString:@", metadata !\"air.arg_type_size\", i32 16, metadata !\"air.arg_type_align_size\", i32 16, metadata !\"air.arg_type_name\", metadata !\"float4\""];
    return [body stringByAppendingFormat:@", metadata !\"air.arg_name\", metadata !\"%@%@\"}", stage, name];
}

// The assembly programs and the fixed functions come with fast_math_disable and fast_math_enable together, which the translator refuses as a contradiction. The generator
// adds the first one only to them, and none of their instructions has a fast flag: it stays, the other one leaves the list.
static NSString *rn_options(NSString *list, NSArray<NSString *> *lines) {
    NSString *enable = nil;
    BOOL disable = NO;
    for (NSString *l in lines) {
        if (![l hasPrefix:@"!"]) continue;
        if ([l hasSuffix:@"!\"air.compile.fast_math_disable\"}"]) disable = YES;
        else if ([l hasSuffix:@"!\"air.compile.fast_math_enable\"}"]) enable = [l componentsSeparatedByString:@" "][0];
    }
    if (!disable || !enable) return list;
    NSRange open = [list rangeOfString:@"!{"];
    NSString *inside = [list substringWithRange:NSMakeRange(NSMaxRange(open), list.length - NSMaxRange(open) - 1)];
    NSMutableArray<NSString *> *nodes = [[inside componentsSeparatedByString:@", "] mutableCopy];
    [nodes removeObject:enable];
    return [NSString stringWithFormat:@"!air.compile_options = !{%@}", [nodes componentsJoinedByString:@", "]];
}

// The module with its language stated as Metal (`!{!"OpenGL GLSL", ...}` or `"OpenGL Program"` becomes Metal 2.4) and its arguments named; the module itself if its text does not parse again.
static NSData *rn_as_metal(void *module) {
    char *text = rn_llvm.print(module);
    if (!text) return nil;
    NSString *ir = [NSString stringWithUTF8String:text];
    rn_llvm.message_free(text);
    const char *dump = getenv("RN_GL_DUMP");      // debugging: the modules as the code generator made them, to this folder
    if (dump) { static _Atomic int n; [ir writeToFile:[NSString stringWithFormat:@"%s/gl%d.ll", dump, n++] atomically:NO encoding:NSUTF8StringEncoding error:nil]; }
    NSString *stage = [ir containsString:@"\n!air.vertex = "] ? @"vs_" : [ir containsString:@"\n!air.fragment = "] ? @"fs_" : @"";
    NSMutableArray<NSString *> *lines = [[ir componentsSeparatedByString:@"\n"] mutableCopy];
    for (NSUInteger i = 0; i < lines.count; i++) {
        if (![lines[i] hasPrefix:@"!"]) continue;
        if ([lines[i] hasPrefix:@"!air.compile_options = "]) lines[i] = rn_options(lines[i], lines);
        else if ([lines[i] containsString:@"\"OpenGL "])      // GLSL, or Program for the assembly programs and the fixed functions
            lines[i] = [lines[i] stringByReplacingOccurrencesOfString:@"\"OpenGL [A-Za-z]+\", i32 [0-9]+, i32 [0-9]+, i32 [0-9]+" withString:@"\"Metal\", i32 2, i32 4, i32 0"
                                                             options:NSRegularExpressionSearch range:NSMakeRange(0, lines[i].length)];
        else if (stage.length) lines[i] = rn_argument(lines[i], stage);
    }
    NSData *utf = [[lines componentsJoinedByString:@"\n"] dataUsingEncoding:NSUTF8StringEncoding];
    void *context = rn_llvm.context_new(), *changed = NULL;
    char *message = NULL;
    NSData *out = nil;
    if (!rn_llvm.parse(context, rn_llvm.buffer_new(utf.bytes, utf.length, "gl"), &changed, &message) && changed) {
        out = rn_bitcode_of(changed);
        rn_llvm.module_free(changed);
    }
    if (message) { rn_log("OpenGL function: its text does not parse: %s", message); rn_llvm.message_free(message); }
    rn_llvm.context_free(context);
    return out;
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
    if (module) { bitcode = rn_as_metal(module); rn_llvm.module_free(module); }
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
