// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Helemen7

// Binary archives: filled, written, read back, and what a pipeline says that must come from one (MTLPipelineOptionFailOnBinaryArchiveMiss).
//   clang -fobjc-arc -framework Foundation -framework Metal rt_archive_test.m -o rt_archive_test
#import <Metal/Metal.h>

static int bad;
#define CHECK(c, ...) do { if (!(c)) { bad++; printf("FAIL line %d: ", __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)
#define WHY(e) ((e).description.UTF8String ?: "-")
static NSString *const shaders = @
"#include <metal_stdlib>\nusing namespace metal;\nconstant uint k [[function_constant(0)]];\n"
"kernel void one(device uint *o [[buffer(0)]], uint i [[thread_position_in_grid]]) { o[i] = i + 1; }\n"
"kernel void two(device uint *o [[buffer(0)]], uint i [[thread_position_in_grid]]) { o[i] = i + 2; }\n"
"kernel void plus(device uint *o [[buffer(0)]], uint i [[thread_position_in_grid]]) { o[i] = i + k; }\n"
"vertex float4 v(uint i [[vertex_id]]) { return float4(float2(i & 1, i >> 1) * 2 - 1, 0, 1); }\n"
"fragment float4 f() { return 1; }\n";

static id<MTLDevice> d;
static id<MTLLibrary> lib;
static MTLComputePipelineDescriptor *kernel(NSString *name, uint32_t k, id<MTLBinaryArchive> a) {
    MTLComputePipelineDescriptor *x = [MTLComputePipelineDescriptor new];
    MTLFunctionConstantValues *v = [MTLFunctionConstantValues new];
    [v setConstantValue:&k type:MTLDataTypeUInt atIndex:0];
    x.computeFunction = k ? [lib newFunctionWithName:name constantValues:v error:nil] : [lib newFunctionWithName:name];
    if (a) x.binaryArchives = @[a];
    return x;
}
static MTLRenderPipelineDescriptor *drawing(MTLPixelFormat format, id<MTLBinaryArchive> a) {
    MTLRenderPipelineDescriptor *x = [MTLRenderPipelineDescriptor new];
    x.vertexFunction = [lib newFunctionWithName:@"v"]; x.fragmentFunction = [lib newFunctionWithName:@"f"];
    x.colorAttachments[0].pixelFormat = format;
    if (a) x.binaryArchives = @[a];
    return x;
}
static BOOL compute(MTLComputePipelineDescriptor *x, BOOL must, NSError **e) {
    return [d newComputePipelineStateWithDescriptor:x options:must ? MTLPipelineOptionFailOnBinaryArchiveMiss : MTLPipelineOptionNone reflection:nil error:e] != nil;
}
static BOOL render(MTLRenderPipelineDescriptor *x, BOOL must, NSError **e) {
    return [d newRenderPipelineStateWithDescriptor:x options:must ? MTLPipelineOptionFailOnBinaryArchiveMiss : MTLPipelineOptionNone reflection:nil error:e] != nil;
}

static void holds(id<MTLBinaryArchive> a, const char *which) {
    NSError *e = nil;
    CHECK(compute(kernel(@"one", 0, a), YES, &e), "%s: the kernel is not found: %s", which, WHY(e));
    CHECK(compute(kernel(@"plus", 5, a), YES, &e), "%s: the specialized kernel is not found: %s", which, WHY(e));
    CHECK(render(drawing(MTLPixelFormatBGRA8Unorm, a), YES, &e), "%s: the render pipeline is not found: %s", which, WHY(e));
    e = nil;
    CHECK(!compute(kernel(@"two", 0, a), YES, &e) && e, "%s: a kernel it lacks is found", which);
    printf("miss, compute: %s %ld\n", e.domain.UTF8String, (long)e.code);
    CHECK(!compute(kernel(@"plus", 6, a), YES, &e), "%s: a kernel with another constant is found", which);
    CHECK(compute(kernel(@"two", 0, a), NO, &e), "%s: a kernel it lacks is not compiled: %s", which, WHY(e));
    e = nil;
    CHECK(!render(drawing(MTLPixelFormatRGBA16Float, a), YES, &e) && e, "%s: a render pipeline of another format is found", which);
    printf("miss, render: %s %ld\n", e.domain.UTF8String, (long)e.code);
}

int main(void) {
    @autoreleasepool {
        d = MTLCreateSystemDefaultDevice();
        printf("device %s\n", d.name.UTF8String);
        NSError *e = nil;
        lib = [d newLibraryWithSource:shaders options:nil error:&e];
        id<MTLBinaryArchive> a = [d newBinaryArchiveWithDescriptor:[MTLBinaryArchiveDescriptor new] error:&e];
        CHECK(lib && a, "library or archive: %s", WHY(e));
        if (!lib || !a) return 1;
        a.label = @"mine";
        CHECK([a.label isEqual:@"mine"] && a.device == d, "label and device");
        CHECK([a addComputePipelineFunctionsWithDescriptor:kernel(@"one", 0, nil) error:&e], "add a kernel: %s", WHY(e));
        CHECK([a addComputePipelineFunctionsWithDescriptor:kernel(@"one", 0, nil) error:&e], "add it twice: %s", WHY(e));
        CHECK([a addComputePipelineFunctionsWithDescriptor:kernel(@"plus", 5, nil) error:&e], "add a specialized kernel: %s", WHY(e));
        CHECK([a addRenderPipelineFunctionsWithDescriptor:drawing(MTLPixelFormatBGRA8Unorm, nil) error:&e], "add a render pipeline: %s", WHY(e));
        holds(a, "new");
        NSURL *url = [NSURL fileURLWithPath:[NSTemporaryDirectory() stringByAppendingPathComponent:@"rt_archive_test.metallib"]];
        CHECK([a serializeToURL:url error:&e], "write: %s", WHY(e));
        MTLBinaryArchiveDescriptor *x = [MTLBinaryArchiveDescriptor new];
        x.url = url;
        id<MTLBinaryArchive> read = [d newBinaryArchiveWithDescriptor:x error:&e];
        CHECK(read, "read back: %s", WHY(e));
        if (read) holds(read, "read back");
        [[@"not an archive" dataUsingEncoding:NSUTF8StringEncoding] writeToURL:url atomically:YES];
        for (int gone = 0; gone < 2; gone++) {
            e = nil;
            CHECK(![d newBinaryArchiveWithDescriptor:x error:&e] && e, "a file that is %s", gone ? "not there opens" : "no archive opens");
            printf("%s: %s %ld\n", gone ? "missing file" : "other file", e.domain.UTF8String, (long)e.code);
            [NSFileManager.defaultManager removeItemAtURL:url error:nil];
        }
        e = nil;
        printf("must be found, no archive given: %s\n", compute(kernel(@"one", 0, nil), YES, &e) ? "made" : e.domain.UTF8String);
        CHECK(![a serializeToURL:[NSURL fileURLWithPath:@"/no/such/folder/x"] error:&e], "written into a folder that is not there");
        printf(bad ? "%d failures\n" : "all passed\n", bad);
        return bad != 0;
    }
}
