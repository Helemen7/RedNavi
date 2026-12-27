// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Helemen7

// Argument encoders made from reflection, the reflection of functions and of kernels with linked functions, and a texture over an IOSurface that only a residency set names.
// The "refl" lines state what Metal reports, for a comparison with another device's.
//   clang -fobjc-arc -framework Foundation -framework Metal -framework IOSurface rt_reflection_test.m -o rt_reflection_test
#import <Metal/Metal.h>
#import <IOSurface/IOSurface.h>

static int bad;
#define CHECK(c, ...) do { if (!(c)) { bad++; printf("FAIL line %d: ", __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

static NSString *const shaders = @
"#include <metal_stdlib>\nusing namespace metal;\n"
"struct Inner { float4 tint; device uint *more; };\n"
"struct Args { texture2d<float, access::read> image [[id(0)]]; device uint *out [[id(1)]]; uint n [[id(2)]]; sampler s [[id(3)]]; array<texture2d<float>, 3> many [[id(4)]]; };\n"
"kernel void through(constant Args &args [[buffer(2)]], device uint *plain [[buffer(0)]], uint i [[thread_position_in_grid]]) {\n"
"    args.out[i] = uint(args.image.read(uint2(i, 0)).z * 255 + 0.5) + args.n; plain[i] = i; }\n"
"struct V { float4 at [[position]]; float2 uv; };\n"
"vertex V v(uint i [[vertex_id]], constant Args &args [[buffer(1)]], constant Inner &in [[buffer(3)]]) { V o; o.at = float4(float2(i & 1, i >> 1) * 2 - 1, 0, 1) * in.tint; o.uv = args.n; return o; }\n"
"fragment float4 f(V p [[stage_in]], constant Args &args [[buffer(4)]], texture2d<float> direct [[texture(0)]]) { return args.many[1].sample(args.s, p.uv) + direct.sample(args.s, p.uv); }\n";
static NSString *const linkedShaders = @
"#include <metal_stdlib>\nusing namespace metal;\n"
"[[visible]] uint addOne(uint x);\n[[visible]] uint timesThree(uint x);\n"
"kernel void k(device uint *o [[buffer(0)]], constant uint &n [[buffer(1)]], texture2d<float, access::read_write> t [[texture(2)]], uint i [[thread_position_in_grid]]) {\n"
"    o[i] = timesThree(addOne(i)) + n; t.write(t.read(uint2(i, 0)) + 1, uint2(i, 0)); }\n";
static NSString *const visibleShaders = @
"#include <metal_stdlib>\nusing namespace metal;\n[[visible]] uint addOne(uint x) { return x + 1; }\n[[visible]] uint timesThree(uint x) { return x * 3; }\n";

static void say(NSString *what, MTLStructType *s, int depth) {
    for (MTLStructMember *m in s.members) {
        printf("refl %s %*s.%s offset %lu type %lu index %lu\n", what.UTF8String, depth * 2, "", m.name.UTF8String, (unsigned long)m.offset, (unsigned long)m.dataType, (unsigned long)m.argumentIndex);
        if (m.structType) say(what, m.structType, depth + 1);
    }
}
static void describe(NSString *what, id<MTLBinding> b) {
    printf("refl %s %s kind %ld access %lu index %lu used %d argument %d", what.UTF8String, b.name.UTF8String, (long)b.type, (unsigned long)b.access, (unsigned long)b.index, b.used, b.argument);
    if (b.type == MTLBindingTypeBuffer) {
        id<MTLBufferBinding> x = (id)b;
        printf(" align %lu size %lu type %lu\n", (unsigned long)x.bufferAlignment, (unsigned long)x.bufferDataSize, (unsigned long)x.bufferDataType);
        say(what, x.bufferStructType, 1);
    } else printf("\n");
}
static id<MTLFunction> function(id<MTLDevice> d, NSString *source, NSString *name) {
    NSError *e = nil;
    id<MTLLibrary> l = [d newLibraryWithSource:source options:nil error:&e];
    id<MTLFunction> f = [l newFunctionWithName:name];
    if (!f) { printf("FAIL %s: %s\n", name.UTF8String, e.description.UTF8String); exit(1); }
    return f;
}

static void encoders(id<MTLDevice> d) {
    const struct { __unsafe_unretained NSString *name; NSUInteger index; } all[] = {{@"through", 2}, {@"v", 1}, {@"v", 3}, {@"f", 4}};
    for (size_t i = 0; i < 4; i++) {
        id<MTLFunction> f = function(d, shaders, all[i].name);
        MTLAutoreleasedArgument r = nil;
        id<MTLArgumentEncoder> e = [f newArgumentEncoderWithBufferIndex:all[i].index reflection:&r], alone = [f newArgumentEncoderWithBufferIndex:all[i].index];
        CHECK(e && alone && e.encodedLength == alone.encodedLength, "%s: encoder", all[i].name.UTF8String);
        CHECK(r && r.index == all[i].index && r.type == MTLArgumentTypeBuffer && r.bufferStructType.members.count, "%s: reflection of the encoder's buffer", all[i].name.UTF8String);
        if (r) describe([NSString stringWithFormat:@"encoder-%@-%lu", all[i].name, (unsigned long)all[i].index], (id)r);
    }
}
static void same(id<MTLDevice> d, NSArray<id<MTLBinding>> *bindings, id<MTLFunction> f, NSUInteger index) {
    for (id<MTLBinding> b in bindings) {
        if (b.type != MTLBindingTypeBuffer || b.index != index) continue;
        id<MTLArgumentEncoder> e = [d newArgumentEncoderWithBufferBinding:(id<MTLBufferBinding>)b], want = [f newArgumentEncoderWithBufferIndex:index];
        CHECK(e && e.encodedLength == want.encodedLength && e.alignment == want.alignment, "%s: encoder of binding %lu: %lu bytes for %lu", f.name.UTF8String, (unsigned long)index,
              (unsigned long)e.encodedLength, (unsigned long)want.encodedLength);
        return;
    }
    CHECK(0, "%s: no binding %lu", f.name.UTF8String, (unsigned long)index);
}
static void bindings(id<MTLDevice> d) {
    NSError *e = nil;
    MTLComputePipelineReflection *r = nil;
    id<MTLFunction> k = function(d, shaders, @"through"), v = function(d, shaders, @"v"), f = function(d, shaders, @"f");
    id<MTLComputePipelineState> p = [d newComputePipelineStateWithFunction:k options:MTLPipelineOptionBindingInfo | MTLPipelineOptionBufferTypeInfo reflection:&r error:&e];
    CHECK(p, "kernel: %s", e.description.UTF8String);
    same(d, r.bindings, k, 2);
    MTLRenderPipelineDescriptor *x = [MTLRenderPipelineDescriptor new];
    x.vertexFunction = v; x.fragmentFunction = f;
    x.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
    MTLRenderPipelineReflection *s = nil;
    CHECK([d newRenderPipelineStateWithDescriptor:x options:MTLPipelineOptionBindingInfo | MTLPipelineOptionBufferTypeInfo reflection:&s error:&e], "render: %s", e.description.UTF8String);
    same(d, s.vertexBindings, v, 1); same(d, s.vertexBindings, v, 3); same(d, s.fragmentBindings, f, 4);
}
static void linked(id<MTLDevice> d) {
    for (int private = 0; private < 2; private++) {
        MTLComputePipelineDescriptor *x = [MTLComputePipelineDescriptor new];
        x.computeFunction = function(d, linkedShaders, @"k");
        MTLLinkedFunctions *l = [MTLLinkedFunctions new];
        NSArray *both = @[function(d, visibleShaders, @"addOne"), function(d, visibleShaders, @"timesThree")];
        if (private) l.privateFunctions = both; else { l.functions = both; l.groups = @{@"math": both}; }
        x.linkedFunctions = l;
        NSError *e = nil;
        MTLComputePipelineReflection *r = nil;
        id<MTLComputePipelineState> p = [d newComputePipelineStateWithDescriptor:x options:MTLPipelineOptionBindingInfo | MTLPipelineOptionBufferTypeInfo reflection:&r error:&e];
        CHECK(p, "kernel with %s functions: %s", private ? "private" : "linked", e.description.UTF8String);
        CHECK(r.bindings.count == 3, "kernel with %s functions: %lu bindings", private ? "private" : "linked", (unsigned long)r.bindings.count);
        for (id<MTLBinding> b in r.bindings) describe(private ? @"private" : @"linked", b);
    }
}

// The kernel reads the surface through an argument buffer; only a set names the texture, the queue's or the command buffer's.
static void surfaces(id<MTLDevice> d, BOOL onQueue) API_AVAILABLE(macos(15.0)) {
    enum { W = 64 };
    IOSurfaceRef io = IOSurfaceCreate((__bridge CFDictionaryRef)@{(id)kIOSurfaceWidth: @(W), (id)kIOSurfaceHeight: @4, (id)kIOSurfaceBytesPerElement: @4, (id)kIOSurfacePixelFormat: @((uint32_t)'BGRA')});
    MTLTextureDescriptor *x = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:W height:4 mipmapped:NO];
    x.usage = MTLTextureUsageShaderRead;
    id<MTLTexture> t = [d newTextureWithDescriptor:x iosurface:io plane:0];
    id<MTLFunction> k = function(d, shaders, @"through");
    NSError *e = nil;
    id<MTLComputePipelineState> p = [d newComputePipelineStateWithFunction:k error:&e];
    id<MTLBuffer> out = [d newBufferWithLength:W * 4 options:0], plain = [d newBufferWithLength:W * 4 options:0];
    id<MTLArgumentEncoder> a = [k newArgumentEncoderWithBufferIndex:2];
    id<MTLBuffer> args = [d newBufferWithLength:a.encodedLength options:0];
    [a setArgumentBuffer:args offset:0];
    [a setTexture:t atIndex:0]; [a setBuffer:out offset:0 atIndex:1];
    *(uint32_t *)[a constantDataAtIndex:2] = 1000;
    id<MTLResidencySet> set = [d newResidencySetWithDescriptor:[MTLResidencySetDescriptor new] error:&e];
    CHECK(t && p && set, "surface, pipeline or set: %s", e.description.UTF8String);
    [set addAllocation:t]; [set addAllocation:out];
    [set commit];
    id<MTLCommandQueue> q = [d newCommandQueue];
    if (onQueue) [q addResidencySet:set];
    for (uint32_t round = 1; round <= 3; round++) {
        IOSurfaceLock(io, 0, NULL);
        uint8_t *row = IOSurfaceGetBaseAddress(io);
        for (int i = 0; i < W; i++) row[i * 4] = (uint8_t)(round * 50 + i);
        IOSurfaceUnlock(io, 0, NULL);
        id<MTLCommandBuffer> c = [q commandBuffer];
        if (!onQueue) [c useResidencySet:set];
        id<MTLComputeCommandEncoder> n = [c computeCommandEncoder];
        [n setComputePipelineState:p];
        [n setBuffer:args offset:0 atIndex:2]; [n setBuffer:plain offset:0 atIndex:0];
        [n dispatchThreads:MTLSizeMake(W, 1, 1) threadsPerThreadgroup:MTLSizeMake(W, 1, 1)];
        [n endEncoding];
        [c commit]; [c waitUntilCompleted];
        int wrong = 0;
        for (uint32_t i = 0; i < W; i++) wrong += ((uint32_t *)out.contents)[i] != 1000 + (uint8_t)(round * 50 + i);
        CHECK(!wrong, "surface named by the %s's set, round %u: %d of %d pixels are old", onQueue ? "queue" : "command buffer", round, wrong, W);
    }
    CFRelease(io);
}

int main(void) {
    @autoreleasepool {
        id<MTLDevice> d = MTLCreateSystemDefaultDevice();
        printf("device %s\n", d.name.UTF8String);
        encoders(d); bindings(d); linked(d);
        if (@available(macOS 15.0, *)) {
            if ([d newResidencySetWithDescriptor:[MTLResidencySetDescriptor new] error:nil]) { surfaces(d, YES); surfaces(d, NO); }
            else printf("no residency sets\n");
        }
        printf(bad ? "%d failures\n" : "all passed\n", bad);
        return bad != 0;
    }
}
