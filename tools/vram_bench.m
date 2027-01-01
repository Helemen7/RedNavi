// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2027 Mateusz Bierowiec and RedNavi contributors
//
// Measures the card's memory as its address cache (TLB) and a change to the page tables affect it, and checks every result. Written to compare starts with and without
// rednavi_vm_fragments and rednavi_vm_map_noflush. It changes nothing on the card. Close games and videos first: they share the memory that is measured.
//
//   vram_bench                     random and dependent reads, a copy, registering memory of the program, then recycle for 10 s. About 15 s in all.
//   vram_bench sizes               random reads of packed lines at more sizes, each in five buffers at different places. A few seconds.
//   vram_bench recycle [s] [wrong] private buffers are made, filled, checked and freed, so that addresses come back with other contents
//   vram_bench register [s] [wrong] memory of the program is registered, read by the card and released, in a loop
//
// "wrong" makes the card look for one wrong pattern in each round, to show that the check notices. To load the card more, run two copies at once.
// "packed": the 64-byte lines follow each other. "paged": each line is on a 4 KB page of its own. Times are the card's own (GPUStartTime to GPUEndTime), except for registering.
// The exit status is 1 if a result was wrong or the card reported an error.
// Build: clang -O2 -fobjc-arc -framework Foundation -framework Metal tools/vram_bench.m -o vram_bench
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <sys/mman.h>
#include <time.h>

// The layout of a test buffer and the work of one thread. Line i starts at word i * stride. A paged line also moves inside its page, so that not all of them fall into the
// same cache set.
typedef struct { uint32_t lines, stride, paged, loops, seed; } Params;
enum { kChainMul = 40741, kChainAdd = 10007 };      // i -> (i * mul + add) % lines visits every line once for lines = 2^n * (1, 3, 5 or 7), and fits 32 bits up to 65536 lines

static NSString *const kSource = @
"#include <metal_stdlib>\n"
"using namespace metal;\n"
"struct Params { uint lines, stride, paged, loops, seed; };\n"
"static inline uint mix(uint x) { x ^= x >> 16; x *= 0x7feb352du; x ^= x >> 15; x *= 0x846ca68bu; x ^= x >> 16; return x; }\n"
"static inline uint at(uint i, constant Params &p) { return i * p.stride + (p.paged ? (i & 63u) * 16u : 0u); }\n"
"static inline uint next(uint s) { return s * 1664525u + 1013904223u; }\n"
"kernel void fill_lines(device uint *b [[buffer(0)]], constant Params &p [[buffer(1)]], uint i [[thread_position_in_grid]]) { b[at(i, p)] = mix(i); }\n"
"kernel void fill_chain(device uint *b [[buffer(0)]], constant Params &p [[buffer(1)]], uint i [[thread_position_in_grid]]) { b[at(i, p)] = (i * 40741u + 10007u) % p.lines; }\n"
"kernel void read_lines(device const uint *b [[buffer(0)]], constant Params &p [[buffer(1)]], device atomic_uint *sum [[buffer(2)]], uint i [[thread_position_in_grid]]) {\n"
"  uint s = i * 0x9E3779B9u + p.seed, t = 0;\n"
"  for (uint k = 0; k < p.loops; k++) { s = next(s); t += b[at(mulhi(s, p.lines), p)]; }\n"
"  atomic_fetch_add_explicit(sum, t, memory_order_relaxed); }\n"
// the sum that read_lines must give, without reading memory
"kernel void expect_lines(constant Params &p [[buffer(1)]], device atomic_uint *sum [[buffer(2)]], uint i [[thread_position_in_grid]]) {\n"
"  uint s = i * 0x9E3779B9u + p.seed, t = 0;\n"
"  for (uint k = 0; k < p.loops; k++) { s = next(s); t += mix(mulhi(s, p.lines)); }\n"
"  atomic_fetch_add_explicit(sum, t, memory_order_relaxed); }\n"
"kernel void chase(device const uint *b [[buffer(0)]], constant Params &p [[buffer(1)]], device uint *end [[buffer(2)]]) {\n"
"  uint x = 0; for (uint k = 0; k < p.loops; k++) x = b[at(x, p)]; end[0] = x; }\n"
"kernel void fill_words(device uint *b [[buffer(0)]], constant uint &key [[buffer(1)]], uint i [[thread_position_in_grid]]) { b[i] = mix(i ^ key); }\n"
"kernel void check_words(device const uint *b [[buffer(0)]], constant uint &key [[buffer(1)]], device atomic_uint *bad [[buffer(2)]], uint i [[thread_position_in_grid]]) {\n"
"  if (b[i] != mix(i ^ key)) atomic_fetch_add_explicit(bad, 1u, memory_order_relaxed); }\n";

static id<MTLDevice> dev;
static id<MTLCommandQueue> queue;
static NSMutableDictionary<NSString *, id<MTLComputePipelineState>> *pipelines;
static uint64_t wrong;                              // wrong results so far
static bool wrongOnPurpose;

static void stop(NSString *why) { printf("STOP: %s\n", why.UTF8String); exit(1); }
static double now(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW) * 1e-9; }
static uint32_t mix(uint32_t x) { x ^= x >> 16; x *= 0x7feb352du; x ^= x >> 15; x *= 0x846ca68bu; x ^= x >> 16; return x; }
static int compare(const void *a, const void *b) { const double x = *(const double *)a, y = *(const double *)b; return x < y ? -1 : x > y; }
static double median(double *v, int n) { qsort(v, (size_t)n, sizeof(*v), compare); return v[n / 2]; }        // leaves v sorted

static id<MTLBuffer> buffer(NSUInteger bytes, MTLResourceOptions mode) {
    id<MTLBuffer> b = [dev newBufferWithLength:bytes options:mode];
    if (!b) stop([NSString stringWithFormat:@"no buffer of %lu bytes", (unsigned long)bytes]);
    return b;
}

static void dispatch(id<MTLComputeCommandEncoder> e, NSString *kernel, id<MTLBuffer> in, const void *arg, size_t argBytes, id<MTLBuffer> out, NSUInteger threads) {
    [e setComputePipelineState:pipelines[kernel]];
    if (in) [e setBuffer:in offset:0 atIndex:0];
    [e setBytes:arg length:argBytes atIndex:1];
    if (out) [e setBuffer:out offset:0 atIndex:2];
    [e dispatchThreads:MTLSizeMake(threads, 1, 1) threadsPerThreadgroup:MTLSizeMake(MIN(threads, 64u), 1, 1)];
}

static double finish(id<MTLCommandBuffer> c) {       // the seconds the card worked on it
    [c commit]; [c waitUntilCompleted];
    if (c.status != MTLCommandBufferStatusCompleted) stop([NSString stringWithFormat:@"the card reported %@", c.error]);
    return c.GPUEndTime - c.GPUStartTime;
}

static double compute(void (^work)(id<MTLComputeCommandEncoder>)) {
    id<MTLCommandBuffer> c = [queue commandBuffer];
    id<MTLComputeCommandEncoder> e = [c computeCommandEncoder];
    work(e); [e endEncoding];
    return finish(c);
}

// Random reads by 2^20 threads, in billions a second: the median of five runs, after one that warms up.
static double randomReads(id<MTLBuffer> b, Params p, id<MTLBuffer> out) {
    const NSUInteger threads = 1u << 20; uint32_t *sum = out.contents; double v[5];
    compute(^(id<MTLComputeCommandEncoder> e) { dispatch(e, @"fill_lines", b, &p, sizeof(p), nil, p.lines); });
    sum[0] = 0; compute(^(id<MTLComputeCommandEncoder> e) { dispatch(e, @"expect_lines", nil, &p, sizeof(p), out, threads); });
    const uint32_t expected = sum[0];
    for (int k = 0; k < 6; k++) {
        sum[0] = 0;
        const double t = compute(^(id<MTLComputeCommandEncoder> e) { dispatch(e, @"read_lines", b, &p, sizeof(p), out, threads); });
        if (sum[0] != expected) { wrong++; printf("  WRONG SUM: %u lines, %s\n", p.lines, p.paged ? "paged" : "packed"); }
        if (k) v[k - 1] = t;
    }
    return (double)threads * p.loops / median(v, 5) * 1e-9;
}

// One thread, and each read gives the address of the next one: nanoseconds for a read.
static double dependentReads(id<MTLBuffer> b, Params p, id<MTLBuffer> out) {
    uint32_t *end = out.contents, expected = 0; double v[5];
    p.loops = 65536;
    for (uint32_t k = 0; k < p.loops; k++) expected = (expected * kChainMul + kChainAdd) % p.lines;
    compute(^(id<MTLComputeCommandEncoder> e) { dispatch(e, @"fill_chain", b, &p, sizeof(p), nil, p.lines); });
    for (int k = 0; k < 6; k++) {
        end[0] = ~0u;
        const double t = compute(^(id<MTLComputeCommandEncoder> e) { dispatch(e, @"chase", b, &p, sizeof(p), out, 1); });
        if (end[0] != expected) { wrong++; printf("  WRONG CHAIN: %u lines, %s\n", p.lines, p.paged ? "paged" : "packed"); }
        if (k) v[k - 1] = t;
    }
    return median(v, 5) / p.loops * 1e9;
}

static void reads(void) {
    static const uint32_t sizes[] = {512, 2048, 8192, 16384, 65536};
    id<MTLBuffer> out = buffer(16, MTLResourceStorageModeShared);
    printf("  lines | random reads, billion/s: packed, paged, ratio | dependent read, ns: packed, paged\n");
    for (size_t n = 0; n < sizeof(sizes) / sizeof(*sizes); n++) @autoreleasepool {
        double rate[2], ns[2];
        for (uint32_t paged = 0; paged < 2; paged++) {
            const Params p = {sizes[n], paged ? 1024 : 16, paged, 256, 7u + (uint32_t)n};
            id<MTLBuffer> b = buffer((NSUInteger)p.lines * p.stride * 4, MTLResourceStorageModePrivate);
            rate[paged] = randomReads(b, p, out); ns[paged] = dependentReads(b, p, out);
        }
        printf("  %5u | %6.1f %6.1f %6.2f | %5.0f %5.0f\n", sizes[n], rate[0], rate[1], rate[0] / rate[1], ns[0], ns[1]);
    }
}

// Five buffers of each size stay alive together, with a spacer of another length after each, so that they do not all start at the same offset of a 2 MB block.
static void sizes(void) {
    static const uint32_t lines[] = {4096, 8192, 10240, 12288, 14336, 16384, 20480, 24576, 28672, 32768, 49152, 65536};
    enum { kPlaces = 5 };
    id<MTLBuffer> out = buffer(16, MTLResourceStorageModeShared);
    printf("  lines    KB | random reads of packed lines, billion/s: median of five buffers | each buffer, in the order they were made\n");
    for (size_t n = 0; n < sizeof(lines) / sizeof(*lines); n++) @autoreleasepool {
        const Params p = {lines[n], 16, 0, 256, 7u + (uint32_t)n};
        NSMutableArray<id<MTLBuffer>> *b = [NSMutableArray array], *spacers = [NSMutableArray array];
        double v[kPlaces], sorted[kPlaces];
        for (int k = 0; k < kPlaces; k++) {
            [b addObject:buffer((NSUInteger)p.lines * 64, MTLResourceStorageModePrivate)];
            [spacers addObject:buffer((NSUInteger)(2 * k + 1) * 65536, MTLResourceStorageModePrivate)];
        }
        for (int k = 0; k < kPlaces; k++) v[k] = sorted[k] = randomReads(b[(NSUInteger)k], p, out);
        printf("  %5u %5u | %6.1f |", p.lines, p.lines / 16, median(sorted, kPlaces));
        for (int k = 0; k < kPlaces; k++) printf(" %6.1f", v[k]);
        printf("\n");
    }
}

static void copy(void) {
    @autoreleasepool {
        const NSUInteger bytes = 256u << 20; double v[9];
        id<MTLBuffer> a = buffer(bytes, MTLResourceStorageModePrivate), b = buffer(bytes, MTLResourceStorageModePrivate);
        for (int k = 0; k < 10; k++) {
            id<MTLCommandBuffer> c = [queue commandBuffer];
            id<MTLBlitCommandEncoder> e = [c blitCommandEncoder];
            [e copyFromBuffer:a sourceOffset:0 toBuffer:b destinationOffset:0 size:bytes]; [e endEncoding];
            const double t = finish(c);
            if (k) v[k - 1] = t;
        }
        printf("copy of 256 MB in video memory: %.1f GB/s\n", bytes / median(v, 9) * 1e-9);
    }
}

static id<MTLBuffer> registered(void *memory, size_t bytes) {
    id<MTLBuffer> b = [dev newBufferWithBytesNoCopy:memory length:bytes options:MTLResourceStorageModeShared deallocator:nil];
    if (!b) stop([NSString stringWithFormat:@"%zu bytes could not be registered", bytes]);
    return b;
}

static void *ownMemory(size_t bytes) {
    void *m = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
    if (m == MAP_FAILED) stop(@"mmap failed");
    return m;
}

static void registerTimes(void) {
    static const size_t kb[] = {4, 64, 1024, 8192};
    enum { kTimes = 300 }; double v[kTimes];
    printf("registering memory with the card (newBufferWithBytesNoCopy), wall clock\n");
    for (size_t i = 0; i < sizeof(kb) / sizeof(*kb); i++) {
        const size_t bytes = kb[i] << 10; void *m = ownMemory(bytes);
        memset(m, 1, bytes);
        for (int k = 0; k < kTimes; k++) @autoreleasepool {
            const double t = now(); id<MTLBuffer> b = registered(m, bytes); v[k] = (now() - t) * 1e6; (void)b;
        }
        const double middle = median(v, kTimes);
        printf("  %5zu KB: median %.0f us, 95 %% within %.0f us\n", kb[i], middle, v[kTimes * 95 / 100]);
        munmap(m, bytes);
    }
}

static void recycle(double seconds) {
    NSMutableArray<id<MTLBuffer>> *alive = [NSMutableArray array]; NSMutableArray<NSNumber *> *keys = [NSMutableArray array];
    id<MTLBuffer> out = buffer(16, MTLResourceStorageModeShared); uint32_t *bad = out.contents; bad[0] = 0;
    uint64_t buffers = 0, made = 0, checked = 0, held = 0; const double start = now();
    srand48(1);
    while (now() - start < seconds) @autoreleasepool {
        const NSUInteger first = alive.count;
        for (int k = 0; k < 8 && held < (2ull << 30); k++) {                // 64 KB to 32 MB each
            id<MTLBuffer> b = buffer((NSUInteger)(65536 * exp(drand48() * log(512))) & ~(NSUInteger)4095, MTLResourceStorageModePrivate);
            [alive addObject:b]; [keys addObject:@((uint32_t)lrand48())];
            held += b.length; made += b.length; buffers++;
        }
        compute(^(id<MTLComputeCommandEncoder> e) {
            for (NSUInteger i = first; i < alive.count; i++) { const uint32_t key = keys[i].unsignedIntValue; dispatch(e, @"fill_words", alive[i], &key, 4, nil, alive[i].length / 4); }
        });
        compute(^(id<MTLComputeCommandEncoder> e) {
            for (NSUInteger i = 0; i < alive.count; i++) {
                const uint32_t key = keys[i].unsignedIntValue + (wrongOnPurpose && !i);
                dispatch(e, @"check_words", alive[i], &key, 4, out, alive[i].length / 4);
            }
        });
        for (id<MTLBuffer> b in alive) checked += b.length;
        while (alive.count > 40 || held > (1536ull << 20)) {
            const NSUInteger i = (NSUInteger)(drand48() * alive.count);
            held -= alive[i].length; [alive removeObjectAtIndex:i]; [keys removeObjectAtIndex:i];
        }
    }
    wrong += bad[0];
    printf("recycle, %.0f s: %llu private buffers (%.1f GB), %.1f GB checked, wrong words %u\n", seconds, buffers, made * 1e-9, checked * 1e-9, bad[0]);
}

static void registerLoop(double seconds) {
    enum { kBlocks = 24, kAtOnce = 6 }; void *memory[kBlocks]; size_t bytes[kBlocks]; uint32_t key[kBlocks];
    id<MTLBuffer> out = buffer(16, MTLResourceStorageModeShared); uint32_t *bad = out.contents; bad[0] = 0;
    srand48(getpid());
    for (int i = 0; i < kBlocks; i++) {                                     // 4 KB to 1 MB, each with a pattern of its own
        bytes[i] = (size_t)4096 << (i % 9); key[i] = (uint32_t)lrand48(); memory[i] = ownMemory(bytes[i]);
        for (size_t j = 0; j < bytes[i] / 4; j++) ((uint32_t *)memory[i])[j] = mix((uint32_t)j ^ key[i]);
    }
    uint64_t count = 0, reused = 0, total = 0; NSMutableSet<NSNumber *> *addresses = [NSMutableSet set]; const double start = now();
    while (now() - start < seconds) @autoreleasepool {
        NSMutableArray<id<MTLBuffer>> *b = [NSMutableArray array]; NSMutableArray<NSNumber *> *keys = [NSMutableArray array];
        for (int k = 0; k < kAtOnce; k++) {
            const int i = (int)(drand48() * kBlocks);
            [b addObject:registered(memory[i], bytes[i])]; [keys addObject:@(key[i] + (wrongOnPurpose && !k))];
            NSNumber *address = @(b.lastObject.gpuAddress);
            if ([addresses containsObject:address]) reused++; else [addresses addObject:address];
            count++; total += bytes[i];
        }
        compute(^(id<MTLComputeCommandEncoder> e) {
            for (NSUInteger k = 0; k < kAtOnce; k++) { const uint32_t want = keys[k].unsignedIntValue; dispatch(e, @"check_words", b[k], &want, 4, out, b[k].length / 4); }
        });
    }
    wrong += bad[0];
    printf("register, %.0f s: %llu registrations (%.1f GB), %llu of them at an address on the card used before, wrong words %u\n", seconds, count, total * 1e-9, reused, bad[0]);
}

int main(int argc, char **argv) {
    @autoreleasepool {
        setbuf(stdout, NULL);
        const char *mode = argc > 1 ? argv[1] : ""; const double seconds = argc > 2 ? atof(argv[2]) : 10;
        wrongOnPurpose = argc > 3 && !strcmp(argv[3], "wrong");
        const bool known = !*mode || !strcmp(mode, "sizes") || !strcmp(mode, "recycle") || !strcmp(mode, "register");
        if (!known || seconds <= 0 || (argc > 3 && !wrongOnPurpose)) { fprintf(stderr, "usage: vram_bench [sizes | recycle [seconds [wrong]] | register [seconds [wrong]]]\n"); return 2; }
        dev = MTLCreateSystemDefaultDevice(); if (!dev) stop(@"no Metal device");
        queue = [dev newCommandQueue]; pipelines = [NSMutableDictionary dictionary];
        NSError *error = nil; id<MTLLibrary> library = [dev newLibraryWithSource:kSource options:nil error:&error];
        if (!library) stop(error.description);
        for (NSString *name in @[@"fill_lines", @"fill_chain", @"read_lines", @"expect_lines", @"chase", @"fill_words", @"check_words"]) {
            pipelines[name] = [dev newComputePipelineStateWithFunction:[library newFunctionWithName:name] error:&error];
            if (!pipelines[name]) stop(error.description);
        }
        printf("device: %s\n", dev.name.UTF8String);
        if (!*mode) { reads(); copy(); registerTimes(); recycle(seconds); }
        else if (!strcmp(mode, "sizes")) sizes();
        else if (!strcmp(mode, "recycle")) recycle(seconds);
        else registerLoop(seconds);
        printf("wrong results: %llu\n", wrong);
        return wrong != 0;
    }
}
