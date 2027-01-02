// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Helemen7

#import "rt.h"
#include <dlfcn.h>
#include <pthread.h>
#include <pthread/qos.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <sys/stat.h>
#include <unistd.h>

// Which processes get the plug-in: all by default. /Users/Shared/rednavi-off keeps it from every process, rednavi-deny from the ones it names (one per line), and rednavi-on, with names in it,
// from every other. RN_METAL_COMPUTE in the environment lets a process in whatever the last two say.
static BOOL rn_listed(NSString *path, BOOL absent, BOOL empty) {
    NSString *names = [NSString stringWithContentsOfFile:path encoding:NSUTF8StringEncoding error:nil];
    if (!names) return absent;
    NSArray *lines = [[names componentsSeparatedByCharactersInSet:NSCharacterSet.newlineCharacterSet] filteredArrayUsingPredicate:[NSPredicate predicateWithFormat:@"length > 0"]];
    return lines.count ? [lines containsObject:@(getprogname())] : empty;
}
BOOL rn_gate(void) {
    static BOOL on;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        if (access("/Users/Shared/rednavi-off", F_OK) == 0) return;
        on = getenv("RN_METAL_COMPUTE") || (!rn_listed(@"/Users/Shared/rednavi-deny", NO, NO) && rn_listed(@"/Users/Shared/rednavi-on", YES, YES));
    });
    return on;
}

static NSString *rn_driver;
const char *rn_driver_path(void) { return rn_driver.fileSystemRepresentation; }

static BOOL rn_ensure_private_dir(const char *path) {
    if (mkdir(path, 0700) != 0 && errno != EEXIST) return NO;
    struct stat st;
    if (lstat(path, &st) != 0) return NO;
    if (!S_ISDIR(st.st_mode)) return NO;     // reject symlinks and non-directories
    if (st.st_uid != geteuid()) return NO;   // reject directories owned by another user
    if ((st.st_mode & 0022) != 0) return NO; // reject group/other write access
    return YES;
}

static BOOL rn_cache_usable(NSString *dir, BOOL sharedFallback) {
    if (!dir.length) return NO;
    const char *cdir = dir.fileSystemRepresentation;
    if (sharedFallback) {      // directly under a sticky system folder: with a parent of our own, the user who made that parent could swap the others' folders
        if (!rn_ensure_private_dir(cdir)) return NO;
    } else {
        if (![NSFileManager.defaultManager createDirectoryAtPath:dir
                                   withIntermediateDirectories:YES
                                                    attributes:@{NSFilePosixPermissions: @0700}
                                                         error:nil]) {
            return NO;
        }
        struct stat st;
        if (lstat(cdir, &st) != 0 || !S_ISDIR(st.st_mode) || st.st_uid != geteuid()) return NO;
    }
    char probe[PATH_MAX];
    if (snprintf(probe, sizeof probe, "%s/.probe-%d", cdir, (int)getpid()) >= (int)sizeof probe) return NO;
    unlink(probe);
    const int fd = open(probe, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0) return NO;
    close(fd);
    unlink(probe);
    return YES;
}

static NSString *rn_choose_cache(void) {
    const unsigned uid = (unsigned)geteuid();
    NSString *ident = NSBundle.mainBundle.bundleIdentifier;
    if (!ident.length) ident = @(getprogname() ?: "default");
    ident = [ident stringByReplacingOccurrencesOfString:@"/" withString:@"_"];

    NSString *userCaches = NSSearchPathForDirectoriesInDomains(NSCachesDirectory, NSUserDomainMask, YES).firstObject;
    if (userCaches.length) {
        NSString *tier1 = [[userCaches stringByAppendingPathComponent:ident] stringByAppendingPathComponent:@"org.rednavi.m2rt"];
        if (rn_cache_usable(tier1, NO)) return tier1;
    }
    NSString *tier2 = [NSString stringWithFormat:@"/Users/Shared/rednavi-m2v-cache-u%u", uid];
    if (rn_cache_usable(tier2, YES)) return tier2;
    NSString *tier3 = [NSString stringWithFormat:@"/private/var/tmp/rednavi-m2v-cache-u%u", uid];
    if (rn_cache_usable(tier3, YES)) return tier3;
    return nil;
}
rn_rt_device *rn_rt(void) {
    static rn_rt_device *d;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        // The loader and the driver are the bundle's own, next to rn_m2rt; RN_RT_VK names another folder that has them, and RN_RT_VK="" takes the system's Vulkan (lavapipe, in tests).
        Dl_info info;
        NSString *folder = nil;
        if (getenv("RN_RT_VK")) folder = @(getenv("RN_RT_VK"));
        else if (dladdr((const void *)rn_rt, &info)) folder = [@(info.dli_fname).stringByDeletingLastPathComponent.stringByDeletingLastPathComponent stringByAppendingPathComponent:@"Resources/vk"];
        NSString *cache = rn_choose_cache();
        const BOOL own = folder.length != 0;
        // RADV's disk cache stays off (rn-m2rt manages its own validated pipeline cache).
        // Enable RDNA 3 DCC and fast-clears for non-WindowServer applications: verified bit-exact
        // across 4K 7-format clear/blend/compute/sample/readback, 14 regression tests + kill test,
        // and RX 7600 / RX 7800 XT validation. WindowServer stays off unless /Users/Shared/rednavi-dcc
        // opts in, and /Users/Shared/rednavi-nodcc provides a global kill switch.
        setenv("MESA_SHADER_CACHE_DISABLE", "true", 0);
        const BOOL ws = strcmp(getprogname(), "WindowServer") == 0;
        if ((ws && access("/Users/Shared/rednavi-dcc", F_OK) != 0) || access("/Users/Shared/rednavi-nodcc", F_OK) == 0)
            setenv("RADV_DEBUG", "nodcc,nofastclears", 0);
        if (own) rn_driver = [folder stringByAppendingPathComponent:@"libvulkan_radeon.dylib"];
        d = rn_rt_abi() != RN_RT_ABI ? NULL : rn_rt_device_new(own ? [folder stringByAppendingPathComponent:@"libvulkan.1.dylib"].UTF8String : NULL,
                                                              rn_driver.UTF8String, cache.fileSystemRepresentation);
        rn_log("runtime: %s", d ? rn_rt_device_name(d) : rn_rt_error());
    });
    return d;
}
BOOL rn_compute_usable(void) { return rn_gate() && rn_rt() != NULL; }      // plugin.m: no device at all for a process where it is not

NSError *rn_rt_nserror(NSErrorDomain domain, NSInteger code, NSString *what) {
    return [NSError errorWithDomain:domain code:code userInfo:@{NSLocalizedDescriptionKey: [NSString stringWithFormat:@"%@: %s", what, rn_rt_error()]}];
}
uint32_t rn_u32(NSUInteger v) { return v > UINT32_MAX ? UINT32_MAX : (uint32_t)v; }
void rn_refused(const char *what) {
    static NSMutableSet *told;
    static dispatch_once_t once;
    dispatch_once(&once, ^{ told = [NSMutableSet new]; });
    NSString *line = [NSString stringWithFormat:@"%s refused: %s", what, rn_rt_error()];
    @synchronized (told) {
        if (told.count >= 200 || [told containsObject:line]) return;
        [told addObject:line];
    }
    rn_log("%s", line.UTF8String);
}

// Firefox's WebRender Renderer thread and macOS GCD worker queues use 512 KB stacks, which AIR->SPIR-V
// structurization and RADV/LLVM compilation can overflow (SIGBUS). Hop to an 8 MB pthread when below 2 MB.
static void *rn_big_stack_entry(void *ctx) {
    void (^work)(void) = (__bridge void (^)(void))ctx;
    @autoreleasepool { work(); }
    return NULL;
}
void rn_on_big_stack(void (NS_NOESCAPE ^work)(void)) {
    if (pthread_get_stacksize_np(pthread_self()) >= (2u << 20)) { work(); return; }
    pthread_attr_t attr;
    if (pthread_attr_init(&attr) != 0) { work(); return; }
    pthread_t th;
    (void)pthread_attr_set_qos_class_np(&attr, qos_class_self(), 0);
    const int ok = pthread_attr_setstacksize(&attr, 8u << 20) == 0 &&
                   pthread_create(&th, &attr, rn_big_stack_entry, (__bridge void *)work) == 0;
    pthread_attr_destroy(&attr);
    if (ok) pthread_join(th, NULL);
    else work();
}

// Optional rn-m2rt capability queries resolved via dlsym so RedNavi builds cleanly against upstream rn-m2rt too.
static struct {
    int (*restart_index)(const rn_rt_device *);
    int (*sample_count)(const rn_rt_device *, uint32_t);
    char *(*function_reflection)(const rn_rt_function *);
} rn_opt_caps;

static void rn_opt_caps_resolve(void) {
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        Dl_info info;
        if (dladdr((const void *)rn_rt_abi, &info) && info.dli_fname) {
            void *rtlib = dlopen(info.dli_fname, RTLD_NOLOAD | RTLD_NOW);
            if (rtlib) {
                rn_opt_caps.restart_index = dlsym(rtlib, "rn_rt_supports_restart_index");
                rn_opt_caps.sample_count = dlsym(rtlib, "rn_rt_supports_sample_count");
                rn_opt_caps.function_reflection = dlsym(rtlib, "rn_rt_function_reflection");
            }
        }
    });
}

char *rn_function_json(const rn_rt_function *f) {
    rn_opt_caps_resolve();
    if (rn_opt_caps.function_reflection) return rn_opt_caps.function_reflection(f);
    return rn_rt_compute_reflection(f->library, f->name, f->constants, f->nconstants);      // an older library: kernels only, without their linked functions
}

BOOL rn_supports_restart_index(void) {
    rn_opt_caps_resolve();
    rn_rt_device *d = rn_rt();
    if (!d) return NO;
    return rn_opt_caps.restart_index ? (rn_opt_caps.restart_index(d) != 0) : YES;
}

BOOL rn_supports_sample_count(NSUInteger count) {
    rn_opt_caps_resolve();
    rn_rt_device *d = rn_rt();
    if (!d || count > UINT32_MAX) return NO;
    if (rn_opt_caps.sample_count) return rn_opt_caps.sample_count(d, (uint32_t)count) != 0;
    return count == 1 || count == 2 || count == 4 || count == 8;
}

void rn_make(Class k, Class sup, const char *name, const char *enc, id block) {
    SEL s = sel_registerName(name);
    Method m = class_getInstanceMethod(sup, s);
    class_addMethod(k, s, imp_implementationWithBlock(block), m ? method_getTypeEncoding(m) : enc);
}

static MTLComputePipelineDescriptor *rn_descriptor(id<MTLFunction> f) {
    MTLComputePipelineDescriptor *d = [MTLComputePipelineDescriptor new];
    d.computeFunction = f;
    return d;
}
static id rn_library_file(id self, NSString *path, NSError **error) {
    NSData *data = path ? [NSData dataWithContentsOfFile:path options:NSDataReadingMappedIfSafe error:error] : nil;
    if (data) return [[RedNaviMTLLibrary alloc] initWithDevice:self data:data error:error];
    if (error && !path) *error = [NSError errorWithDomain:MTLLibraryErrorDomain code:MTLLibraryErrorUnsupported userInfo:@{NSLocalizedDescriptionKey: @"no default library"}];
    return nil;
}

// Everything the device makes. What is not here yet is Metal's base class's, which has no driver below it.
void rn_compute_install(Class k, Class sup) {
    rn_resolver_install();
    rn_caps_install(k, sup);
    rn_texture_install(k, sup);
    rn_shared_install(k, sup);
    rn_sampler_install(k, sup);
    rn_heap_install(k, sup);
    rn_render_install(k, sup);
    rn_argument_install(k, sup);
    rn_stitch_install(k, sup);
    rn_dynamic_install(k, sup);
    rn_indirect_install(k, sup);
    rn_residency_install(k, sup);
    rn_archive_install(k, sup);
    // The working set is the card's VRAM less 1 GB kept for the system, as in compute.m. The base class answers from system memory.
    rn_make(k, sup, "recommendedMaxWorkingSetSize", "Q16@0:8", ^uint64_t(id self) {
        const uint64_t v = rn_rt_device_vram(rn_rt());
        return v > (2ull << 30) ? v - (1ull << 30) : (v ? v : (4ull << 30));
    });
    rn_make(k, sup, "currentAllocatedSize", "Q16@0:8", ^NSUInteger(id self) { return (NSUInteger)rn_allocated; });
    rn_make(k, sup, "newCommandQueue", "@16@0:8", ^uintptr_t(id self) { return GIVE([[RedNaviMTLCommandQueue alloc] initWithDevice:self max:0]); });
    rn_make(k, sup, "newCommandQueueWithMaxCommandBufferCount:", "@24@0:8Q16", ^uintptr_t(id self, NSUInteger n) { return GIVE([[RedNaviMTLCommandQueue alloc] initWithDevice:self max:n]); });
    rn_make(k, sup, "newCommandQueueWithDescriptor:", "@24@0:8@16", ^uintptr_t(id self, id d) { return GIVE([[RedNaviMTLCommandQueue alloc] initWithDevice:self max:[[d valueForKey:@"maxCommandBufferCount"] unsignedIntegerValue]]); });

    rn_make(k, sup, "newBufferWithLength:options:", "@32@0:8Q16Q24", ^uintptr_t(id self, NSUInteger n, NSUInteger o) { return GIVE([[RedNaviMTLBuffer alloc] initWithDevice:self length:n options:o bytes:NULL]); });
    rn_make(k, sup, "newBufferWithBytes:length:options:", "@40@0:8r^v16Q24Q32", ^uintptr_t(id self, const void *p, NSUInteger n, NSUInteger o) {
        return GIVE([[RedNaviMTLBuffer alloc] initWithDevice:self length:n options:o bytes:p]);
    });
    rn_make(k, sup, "newBufferWithBytesNoCopy:length:options:deallocator:", "@48@0:8^v16Q24Q32@?40", ^uintptr_t(id self, void *p, NSUInteger n, NSUInteger o, void (^dealloc)(void *, NSUInteger)) {
        return GIVE([[RedNaviMTLBuffer alloc] initWithDevice:self noCopy:p length:n options:o deallocator:dealloc]);
    });

    rn_make(k, sup, "newLibraryWithData:error:", "@32@0:8@16^@24", ^uintptr_t(id self, dispatch_data_t data, NSError **error) {
        const void *p = NULL;
        size_t n = 0;
        dispatch_data_t whole = data ? dispatch_data_create_map(data, &p, &n) : nil;
        NSData *bytes = [[NSData alloc] initWithBytesNoCopy:(void *)p length:n deallocator:^(void *b, NSUInteger length) { (void)whole; }];     // the library keeps them
        return GIVE([[RedNaviMTLLibrary alloc] initWithDevice:self data:bytes error:error]);
    });
    rn_make(k, sup, "newLibraryWithURL:error:", "@32@0:8@16^@24", ^uintptr_t(id self, NSURL *u, NSError **error) { return GIVE(rn_library_file(self, u.path, error)); });
    rn_make(k, sup, "newLibraryWithFile:error:", "@32@0:8@16^@24", ^uintptr_t(id self, NSString *p, NSError **error) { return GIVE(rn_library_file(self, p, error)); });
    rn_make(k, sup, "newDefaultLibraryWithBundle:error:", "@32@0:8@16^@24", ^uintptr_t(id self, NSBundle *b, NSError **error) { return GIVE(rn_library_file(self, [b pathForResource:@"default" ofType:@"metallib"], error)); });
    rn_make(k, sup, "newDefaultLibrary", "@16@0:8", ^uintptr_t(id self) { return GIVE(rn_library_file(self, [NSBundle.mainBundle pathForResource:@"default" ofType:@"metallib"], NULL)); });

    // Compute pipelines.
    typedef void (^made)(id<MTLComputePipelineState>, NSError *);
    typedef void (^reflected)(id<MTLComputePipelineState>, MTLComputePipelineReflection *, NSError *);
    static id (^build)(id, id, NSUInteger, NSError **) = ^id(id self, id desc, NSUInteger options, NSError **error) { return [RedNaviMTLComputePipelineState pipelineWithDevice:self descriptor:desc options:options error:error]; };
    static void (^later)(id, id, NSUInteger, void (^)(id, NSError *)) = ^(id self, MTLComputePipelineDescriptor *desc, NSUInteger options, void (^then)(id, NSError *)) {
        desc = [desc copy];
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{ NSError *e = nil; id p = build(self, desc, options, &e); then(p, e); });
    };
    rn_make(k, sup, "newComputePipelineStateWithFunction:error:", "@32@0:8@16^@24", ^uintptr_t(id self, id f, NSError **e) { return GIVE(build(self, rn_descriptor(f), 0, e)); });
    rn_make(k, sup, "newComputePipelineStateWithFunction:options:reflection:error:", "@48@0:8@16Q24^@32^@40", ^uintptr_t(id self, id f, NSUInteger o, void **r, NSError **e) {
        id p = build(self, rn_descriptor(f), o, e);
        if (r) { MTLComputePipelineReflection *x = [p reflection]; *r = x ? (__bridge void *)(__bridge id)CFAutorelease(CFBridgingRetain(x)) : NULL; }
        return GIVE(p);
    });
    rn_make(k, sup, "newComputePipelineStateWithFunction:completionHandler:", "v32@0:8@16@?24", ^(id self, id f, made h) { later(self, rn_descriptor(f), 0, h); });
    rn_make(k, sup, "newComputePipelineStateWithFunction:options:completionHandler:", "v40@0:8@16Q24@?32", ^(id self, id f, NSUInteger o, reflected h) {
        later(self, rn_descriptor(f), o, ^(id p, NSError *e) { h(p, [p reflection], e); });
    });
    rn_make(k, sup, "newComputePipelineStateWithDescriptor:error:", "@32@0:8@16^@24", ^uintptr_t(id self, id d, NSError **e) { return GIVE(build(self, d, 0, e)); });
    rn_make(k, sup, "newComputePipelineStateWithDescriptor:options:reflection:error:", "@48@0:8@16Q24^@32^@40", ^uintptr_t(id self, id d, NSUInteger o, void **r, NSError **e) {
        id p = build(self, d, o, e);
        if (r) { MTLComputePipelineReflection *x = [p reflection]; *r = x ? (__bridge void *)(__bridge id)CFAutorelease(CFBridgingRetain(x)) : NULL; }
        return GIVE(p);
    });
    rn_make(k, sup, "newComputePipelineStateWithDescriptor:completionHandler:", "v32@0:8@16@?24", ^(id self, id d, made h) { later(self, d, 0, h); });
    rn_make(k, sup, "newComputePipelineStateWithDescriptor:options:completionHandler:", "v40@0:8@16Q24@?32", ^(id self, id d, NSUInteger o, reflected h) {
        later(self, d, o, ^(id p, NSError *e) { h(p, [p reflection], e); });
    });

    rn_make(k, sup, "newFence", "@16@0:8", ^uintptr_t(id self) { return GIVE([[RedNaviMTLFence alloc] initWithDevice:self]); });
    rn_make(k, sup, "newSharedEvent", "@16@0:8", ^uintptr_t(id self) { return GIVE([[RedNaviMTLSharedEvent alloc] initWithDevice:self]); });
    rn_make(k, sup, "newEvent", "@16@0:8", ^uintptr_t(id self) { return GIVE([[RedNaviMTLSharedEvent alloc] initWithDevice:self]); });
}
