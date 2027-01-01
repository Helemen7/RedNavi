// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Helemen7

// Textures, samplers, heaps, fences and the blits on them through Metal itself: what an application does, on whatever Metal device this process gets.
//   xcrun metal -o rt_texture_test.metallib rt_texture_test.metal
//   clang -fobjc-arc -framework Foundation -framework Metal -framework IOSurface -framework CoreGraphics rt_texture_test.m -o rt_texture_test
//   rt_texture_test rt_texture_test.metallib
#import <Metal/Metal.h>
#import <IOSurface/IOSurface.h>
#import <objc/runtime.h>
#include <spawn.h>
#include <sys/wait.h>
#include <math.h>
#include <sys/mman.h>
extern char **environ;

static int bad;
#define CHECK(c, ...) do { if (!(c)) { bad++; printf("FAIL line %d: ", __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

static id<MTLDevice> d;
static id<MTLCommandQueue> q;
static id<MTLLibrary> lib;

static id<MTLComputePipelineState> pipeline(NSString *name) {
    static NSMutableDictionary *made;
    if (!made) made = [NSMutableDictionary new];
    if (!made[name]) {
        NSError *e = nil;
        id<MTLComputePipelineState> p = [d newComputePipelineStateWithFunction:[lib newFunctionWithName:name] error:&e];
        CHECK(p, "pipeline %s: %s", name.UTF8String, e.localizedDescription.UTF8String);
        if (p) made[name] = p;
    }
    return made[name];
}
static void finish(id<MTLCommandBuffer> c) {
    [c commit];
    [c waitUntilCompleted];
    CHECK(c.status == MTLCommandBufferStatusCompleted, "command buffer: %s", c.error.localizedDescription.UTF8String);
}
static void compute(NSString *name, void (^bind)(id<MTLComputeCommandEncoder>), MTLSize grid) {
    id<MTLComputePipelineState> p = pipeline(name);
    if (!p) return;
    id<MTLCommandBuffer> c = [q commandBuffer];
    id<MTLComputeCommandEncoder> e = [c computeCommandEncoder];
    [e setComputePipelineState:p];
    bind(e);
    [e dispatchThreads:grid threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
    [e endEncoding];
    finish(c);
}
static void blit(void (^what)(id<MTLBlitCommandEncoder>)) {
    id<MTLCommandBuffer> c = [q commandBuffer];
    id<MTLBlitCommandEncoder> e = [c blitCommandEncoder];
    CHECK(e, "no blit encoder");
    what(e);
    [e endEncoding];
    finish(c);
}

static MTLTextureDescriptor *describe(MTLTextureType type, MTLPixelFormat pf, NSUInteger w, NSUInteger h) {
    MTLTextureDescriptor *x = [MTLTextureDescriptor new];
    x.textureType = type; x.pixelFormat = pf; x.width = w; x.height = h;
    x.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
    return x;
}
static id<MTLTexture> flat(MTLPixelFormat pf, NSUInteger w, NSUInteger h) {
    id<MTLTexture> t = [d newTextureWithDescriptor:describe(MTLTextureType2D, pf, w, h)];
    CHECK(t, "texture format %lu", (unsigned long)pf);
    return t;
}
// Bytes that differ by texel, level and slice.
static void fill(uint8_t *p, size_t n, unsigned seed) { for (size_t i = 0; i < n; i++) p[i] = (uint8_t)(i * 7 + seed * 31 + (i >> 8)); }

static uint8_t rgba_at(id<MTLTexture> t, NSUInteger x, NSUInteger y, NSUInteger level, NSUInteger slice, int channel) {
    uint8_t p[4] = {0};
    [t getBytes:p bytesPerRow:4 bytesPerImage:0 fromRegion:MTLRegionMake2D(x, y, 1, 1) mipmapLevel:level slice:slice];
    return p[channel];
}

// ------------------------------------------------------------------------------------------------ properties
static void properties(void) {
    MTLTextureDescriptor *x = describe(MTLTextureType2D, MTLPixelFormatRGBA8Unorm, 64, 32);
    x.mipmapLevelCount = 5;
    x.storageMode = MTLStorageModeManaged;
    id<MTLTexture> t = [d newTextureWithDescriptor:x];
    CHECK(t, "2D");
    CHECK(t.device == d, "device");
    CHECK(t.textureType == MTLTextureType2D && t.pixelFormat == MTLPixelFormatRGBA8Unorm, "type, format");
    CHECK(t.width == 64 && t.height == 32 && t.depth == 1, "size %lu %lu %lu", t.width, t.height, t.depth);
    CHECK(t.mipmapLevelCount == 5 && t.sampleCount == 1 && t.arrayLength == 1, "levels %lu %lu %lu", t.mipmapLevelCount, t.sampleCount, t.arrayLength);
    CHECK(t.usage == (MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite), "usage 0x%lx", t.usage);
    CHECK(t.storageMode == MTLStorageModeManaged && t.cpuCacheMode == MTLCPUCacheModeDefaultCache, "modes %lu %lu", t.storageMode, t.cpuCacheMode);
    printf("note: hazard %lu, options 0x%lx, allocated %lu, optimized %d, compression %ld\n", t.hazardTrackingMode, t.resourceOptions, t.allocatedSize, t.allowGPUOptimizedContents,
           (long)t.compressionType);
    CHECK(t.allocatedSize >= 64 * 32 * 4, "allocatedSize %lu", t.allocatedSize);
    CHECK(!t.isFramebufferOnly && !t.isShareable && !t.parentTexture && !t.buffer && !t.iosurface && !t.heap && !t.isAliasable, "a plain texture's nils");
    CHECK(t.parentRelativeLevel == 0 && t.parentRelativeSlice == 0 && t.bufferOffset == 0 && t.bufferBytesPerRow == 0, "a plain texture's zeros");
    const MTLTextureSwizzleChannels s = t.swizzle;
    CHECK(s.red == MTLTextureSwizzleRed && s.green == MTLTextureSwizzleGreen && s.blue == MTLTextureSwizzleBlue && s.alpha == MTLTextureSwizzleAlpha, "swizzle");
    CHECK(t.gpuResourceID._impl != 0, "gpuResourceID");
    t.label = @"one";
    CHECK([t.label isEqual:@"one"], "label");
    CHECK([t conformsToProtocol:@protocol(MTLTexture)], "protocol");
    x = describe(MTLTextureType2D, MTLPixelFormatR8Unorm, 8, 8);
    x.usage = MTLTextureUsageUnknown;
    x.storageMode = MTLStorageModePrivate;
    t = [d newTextureWithDescriptor:x];
    CHECK(t && t.storageMode == MTLStorageModePrivate, "private");
    CHECK(t.usage == 0x17, "usage of Unknown answered 0x%lx", t.usage);
    for (NSUInteger n = 1; n <= 8; n *= 2) printf("note: sample count %lu: %d\n", n, [d supportsTextureSampleCount:n]);
    CHECK([d supportsTextureSampleCount:4], "4 samples");
    for (MTLPixelFormat pf = MTLPixelFormatR8Unorm; pf <= MTLPixelFormatR8Unorm; pf++)
        CHECK([d minimumLinearTextureAlignmentForPixelFormat:pf] > 0 && [d minimumTextureBufferAlignmentForPixelFormat:pf] > 0, "alignments");
}

// ------------------------------------------------------------------------------------------------ the CPU's access, levels, slices, formats
static void access_(void) {
    const struct { MTLPixelFormat pf; NSUInteger block, bytes; const char *name; } formats[] = {
        {MTLPixelFormatA8Unorm, 1, 1, "A8"}, {MTLPixelFormatR8Unorm, 1, 1, "R8"}, {MTLPixelFormatRG8Unorm, 1, 2, "RG8"},
        {MTLPixelFormatR16Float, 1, 2, "R16F"}, {MTLPixelFormatRGBA8Unorm, 1, 4, "RGBA8"}, {MTLPixelFormatRGBA8Unorm_sRGB, 1, 4, "RGBA8 sRGB"},
        {MTLPixelFormatBGRA8Unorm, 1, 4, "BGRA8"}, {MTLPixelFormatRGB10A2Unorm, 1, 4, "RGB10A2"}, {MTLPixelFormatBGR10A2Unorm, 1, 4, "BGR10A2"},
        {MTLPixelFormatRG11B10Float, 1, 4, "RG11B10"}, {MTLPixelFormatRGB9E5Float, 1, 4, "RGB9E5"}, {MTLPixelFormatRG16Unorm, 1, 4, "RG16"}, {MTLPixelFormatR32Uint, 1, 4, "R32U"},
        {MTLPixelFormatRGBA16Float, 1, 8, "RGBA16F"}, {MTLPixelFormatRG32Float, 1, 8, "RG32F"}, {MTLPixelFormatRGBA32Float, 1, 16, "RGBA32F"},
        {MTLPixelFormatGBGR422, 2, 4, "GBGR422"},
        {MTLPixelFormatBC1_RGBA, 4, 8, "BC1"}, {MTLPixelFormatBC3_RGBA, 4, 16, "BC3"}, {MTLPixelFormatBC7_RGBAUnorm, 4, 16, "BC7"}};
    for (size_t i = 0; i < sizeof formats / sizeof *formats; i++) @autoreleasepool {
        const NSUInteger w = 32, h = 24, block = formats[i].block;
        const BOOL wide = formats[i].pf == MTLPixelFormatGBGR422;
        const NSUInteger rows = wide ? h : h / block, row = w / block * formats[i].bytes, pitch = row + 32;
        MTLTextureDescriptor *x = describe(MTLTextureType2D, formats[i].pf, w, h);
        x.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> t = [d newTextureWithDescriptor:x];
        CHECK(t, "%s", formats[i].name);
        if (!t) continue;
        CHECK(t.pixelFormat == formats[i].pf, "%s format", formats[i].name);
        uint8_t *in = malloc(pitch * rows), *out = calloc(pitch, rows);
        fill(in, pitch * rows, (unsigned)i);
        [t replaceRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:0 withBytes:in bytesPerRow:pitch];
        [t getBytes:out bytesPerRow:pitch fromRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:0];
        NSUInteger wrong = 0;
        for (NSUInteger y = 0; y < rows; y++) wrong += memcmp(in + y * pitch, out + y * pitch, row) != 0;
        CHECK(!wrong, "%s: %lu rows differ after replaceRegion and getBytes", formats[i].name, wrong);
        free(in); free(out);
    }
    // levels and slices of an array, a part of a level
    MTLTextureDescriptor *x = describe(MTLTextureType2DArray, MTLPixelFormatRGBA8Unorm, 16, 16);
    x.arrayLength = 3; x.mipmapLevelCount = 5;
    id<MTLTexture> t = [d newTextureWithDescriptor:x];
    CHECK(t && t.arrayLength == 3 && t.mipmapLevelCount == 5, "array");
    static uint8_t in[3][5][16 * 16 * 4], out[16 * 16 * 4];
    for (int s = 0; s < 3; s++) for (int l = 0; l < 5; l++) {
        const NSUInteger n = 16 >> l;
        fill(in[s][l], n * n * 4, s * 5 + l);
        [t replaceRegion:MTLRegionMake2D(0, 0, n, n) mipmapLevel:l slice:s withBytes:in[s][l] bytesPerRow:n * 4 bytesPerImage:0];
    }
    for (int s = 0; s < 3; s++) for (int l = 0; l < 5; l++) {
        const NSUInteger n = 16 >> l;
        [t getBytes:out bytesPerRow:n * 4 bytesPerImage:n * n * 4 fromRegion:MTLRegionMake2D(0, 0, n, n) mipmapLevel:l slice:s];
        CHECK(!memcmp(out, in[s][l], n * n * 4), "slice %d level %d", s, l);
    }
    uint8_t part[2 * 2 * 4];
    memset(part, 9, sizeof part);
    [t replaceRegion:MTLRegionMake2D(3, 5, 2, 2) mipmapLevel:0 slice:1 withBytes:part bytesPerRow:8 bytesPerImage:0];
    CHECK(rgba_at(t, 3, 5, 0, 1, 0) == 9 && rgba_at(t, 4, 6, 0, 1, 3) == 9 && rgba_at(t, 2, 5, 0, 1, 0) == in[1][0][(5 * 16 + 2) * 4] && rgba_at(t, 3, 5, 0, 0, 0) == in[0][0][(5 * 16 + 3) * 4], "a part of a level");
    // 3D
    x = describe(MTLTextureType3D, MTLPixelFormatR32Uint, 8, 8);
    x.depth = 4;
    t = [d newTextureWithDescriptor:x];
    CHECK(t && t.depth == 4, "3D");
    uint32_t v[4][8][8], w3[4][8][8] = {{{0}}};
    fill((uint8_t *)v, sizeof v, 77);
    [t replaceRegion:MTLRegionMake3D(0, 0, 0, 8, 8, 4) mipmapLevel:0 slice:0 withBytes:v bytesPerRow:32 bytesPerImage:256];
    [t getBytes:w3 bytesPerRow:32 bytesPerImage:256 fromRegion:MTLRegionMake3D(0, 0, 0, 8, 8, 4) mipmapLevel:0 slice:0];
    CHECK(!memcmp(v, w3, sizeof v), "3D contents");
}

// ------------------------------------------------------------------------------------------------ shaders
static void shaders(void) {
    const NSUInteger n = 16;
    MTLSize grid = MTLSizeMake(n, n, 1);
    for (int storage = 0; storage < 3; storage++) @autoreleasepool {
        MTLTextureDescriptor *x = describe(MTLTextureType2D, MTLPixelFormatRGBA8Unorm, n, n);
        x.storageMode = storage == 0 ? MTLStorageModeShared : storage == 1 ? MTLStorageModeManaged : MTLStorageModePrivate;
        if (storage == 0 && !d.hasUnifiedMemory) x.storageMode = MTLStorageModeShared;
        id<MTLTexture> t = [d newTextureWithDescriptor:x];
        CHECK(t, "storage %d", storage);
        if (!t) continue;
        compute(@"pattern", ^(id<MTLComputeCommandEncoder> e) { [e setTexture:t atIndex:0]; }, grid);
        const BOOL rw = d.readWriteTextureSupport >= MTLReadWriteTextureTier2;
        if (rw) compute(@"invert", ^(id<MTLComputeCommandEncoder> e) { [e setTexture:t atIndex:0]; }, grid);
        id<MTLBuffer> out = [d newBufferWithLength:n * n * 16 options:MTLResourceStorageModeShared];
        compute(@"read2d", ^(id<MTLComputeCommandEncoder> e) { [e setTextures:&t withRange:NSMakeRange(0, 1)]; [e setBuffer:out offset:0 atIndex:0]; }, grid);
        const float *f = out.contents;
        const float *p = f + (5 * n + 3) * 4;
        const int want[4] = {rw ? 252 : 3, rw ? 250 : 5, rw ? 247 : 8, rw ? 0 : 255};
        for (int k = 0; k < 4; k++) CHECK(fabsf(p[k] * 255 - want[k]) < 1, "storage %d channel %d: %f, not %d", storage, k, p[k] * 255, want[k]);
        if (storage == 1) {
            blit(^(id<MTLBlitCommandEncoder> e) { [e synchronizeResource:t]; [e synchronizeTexture:t slice:0 level:0]; });
            CHECK(rgba_at(t, 3, 5, 0, 0, 0) == want[0], "managed after synchronize: %d", rgba_at(t, 3, 5, 0, 0, 0));
        }
    }
}

static void samplers(void) {
    // 2 x 2 texels: 0, 80 over 160, 240, and a level of 200
    MTLTextureDescriptor *x = describe(MTLTextureType2D, MTLPixelFormatR8Unorm, 2, 2);
    x.mipmapLevelCount = 2;
    id<MTLTexture> t = [d newTextureWithDescriptor:x];
    const uint8_t base[4] = {0, 80, 160, 240}, small = 200;
    [t replaceRegion:MTLRegionMake2D(0, 0, 2, 2) mipmapLevel:0 withBytes:base bytesPerRow:2];
    [t replaceRegion:MTLRegionMake2D(0, 0, 1, 1) mipmapLevel:1 withBytes:&small bytesPerRow:1];
    const float where[4][4] = {{0.5, 0.5, 0, 0}, {1.25, 0.25, 0, 0}, {-0.25, 0.25, 0, 0}, {0.25, 0.25, 1, 0}};
    const struct { MTLSamplerMinMagFilter filter; MTLSamplerAddressMode mode; MTLSamplerMipFilter mip; float want[4]; } cases[] = {
        {MTLSamplerMinMagFilterNearest, MTLSamplerAddressModeClampToEdge, MTLSamplerMipFilterNearest, {240, 80, 0, 200}},
        {MTLSamplerMinMagFilterLinear, MTLSamplerAddressModeClampToEdge, MTLSamplerMipFilterNearest, {120, 80, 0, 200}},
        {MTLSamplerMinMagFilterNearest, MTLSamplerAddressModeRepeat, MTLSamplerMipFilterNearest, {240, 0, 80, 200}},
        {MTLSamplerMinMagFilterNearest, MTLSamplerAddressModeMirrorRepeat, MTLSamplerMipFilterNearest, {240, 80, 0, 200}},
        {MTLSamplerMinMagFilterNearest, MTLSamplerAddressModeClampToZero, MTLSamplerMipFilterNotMipmapped, {240, 0, 0, 0}}};
    id<MTLBuffer> in = [d newBufferWithBytes:where length:sizeof where options:0], out = [d newBufferWithLength:64 options:0];
    for (size_t i = 0; i < sizeof cases / sizeof *cases; i++) @autoreleasepool {
        MTLSamplerDescriptor *s = [MTLSamplerDescriptor new];
        s.minFilter = s.magFilter = cases[i].filter; s.sAddressMode = s.tAddressMode = cases[i].mode; s.mipFilter = cases[i].mip; s.label = @"s";
        s.supportArgumentBuffers = YES;
        id<MTLSamplerState> state = [d newSamplerStateWithDescriptor:s];
        CHECK(state && state.gpuResourceID._impl != 0, "sampler %zu", i);
        if (!i) printf("note: a sampler's device is %s, label %s\n", state.device == d ? "the device" : "another object", state.label.UTF8String);
        if ([NSStringFromClass([d class]) hasPrefix:@"RedNavi"]) CHECK(state.device == d && [state.label isEqual:@"s"], "sampler %zu's device and label", i);
        if (!state) continue;
        memset(out.contents, 0, 64);
        compute(@"sampleat", ^(id<MTLComputeCommandEncoder> e) { [e setTexture:t atIndex:0]; [e setSamplerState:state atIndex:0]; [e setBuffer:out offset:0 atIndex:0]; [e setBuffer:in offset:0 atIndex:1]; }, MTLSizeMake(4, 1, 1));
        for (int k = 0; k < 4; k++) {
            const float got = ((float *)out.contents)[k * 4] * 255;
            // the last point with no mipmaps is level 0's first texel
            const float want = k == 3 && cases[i].mip == MTLSamplerMipFilterNotMipmapped ? 0 : cases[i].want[k];
            CHECK(fabsf(got - want) < 1.5, "sampler %zu point %d: %f, not %f", i, k, got, want);
        }
        // LOD clamps at the bind: every point is read from level 1
        compute(@"sampleat", ^(id<MTLComputeCommandEncoder> e) { [e setTexture:t atIndex:0]; [e setSamplerStates:&state lodMinClamps:(float[]){1} lodMaxClamps:(float[]){1} withRange:NSMakeRange(0, 1)]; [e setBuffer:out offset:0 atIndex:0]; [e setBuffer:in offset:0 atIndex:1]; }, MTLSizeMake(4, 1, 1));
        if (cases[i].mip != MTLSamplerMipFilterNotMipmapped) CHECK(fabsf(((float *)out.contents)[0] * 255 - 200) < 1.5, "sampler %zu clamped to level 1: %f", i, ((float *)out.contents)[0] * 255);
    }
    compute(@"sampleconstexpr", ^(id<MTLComputeCommandEncoder> e) { [e setTexture:t atIndex:0]; [e setBuffer:out offset:0 atIndex:0]; }, MTLSizeMake(1, 1, 1));
    CHECK(fabsf(((float *)out.contents)[0] * 255 - 0) < 1.5, "constexpr sampler %f", ((float *)out.contents)[0] * 255);
    // many samplers and textures: indices are not used up by ones that are gone
    for (int i = 0; i < 6000; i++) @autoreleasepool {
        MTLSamplerDescriptor *s = [MTLSamplerDescriptor new];
        s.lodMinClamp = i % 7;
        s.supportArgumentBuffers = YES;
        if (![d newSamplerStateWithDescriptor:s]) { CHECK(NO, "sampler number %d", i); break; }
    }
    for (int i = 0; i < 3000; i++) @autoreleasepool { if (!flat(MTLPixelFormatR8Unorm, 4, 4)) break; }
    // depth comparison
    x = describe(MTLTextureType2D, MTLPixelFormatDepth32Float, 4, 4);
    x.usage = MTLTextureUsageShaderRead; x.storageMode = MTLStorageModePrivate;
    id<MTLTexture> depth = [d newTextureWithDescriptor:x];
    CHECK(depth, "depth texture");
    float half[16];
    for (int i = 0; i < 16; i++) half[i] = 0.5;
    id<MTLBuffer> src = [d newBufferWithBytes:half length:sizeof half options:0];
    blit(^(id<MTLBlitCommandEncoder> e) { [e copyFromBuffer:src sourceOffset:0 sourceBytesPerRow:16 sourceBytesPerImage:64 sourceSize:MTLSizeMake(4, 4, 1) toTexture:depth destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)]; });
    MTLSamplerDescriptor *s = [MTLSamplerDescriptor new];
    s.compareFunction = MTLCompareFunctionLess;
    id<MTLSamplerState> less = [d newSamplerStateWithDescriptor:s];
    compute(@"compare", ^(id<MTLComputeCommandEncoder> e) { [e setTexture:depth atIndex:0]; [e setSamplerState:less atIndex:0]; [e setBuffer:out offset:0 atIndex:0]; }, MTLSizeMake(2, 1, 1));
    CHECK(((float *)out.contents)[0] == 1 && ((float *)out.contents)[1] == 0, "compare %f %f", ((float *)out.contents)[0], ((float *)out.contents)[1]);
}

// ------------------------------------------------------------------------------------------------ every type in a shader
static void types(void) {
    id<MTLTexture> (^make)(MTLTextureType, NSUInteger, NSUInteger, NSUInteger, NSUInteger) = ^(MTLTextureType type, NSUInteger w, NSUInteger h, NSUInteger depth, NSUInteger layers) {
        MTLTextureDescriptor *x = describe(type, MTLPixelFormatR32Float, w, h);
        x.depth = depth; x.arrayLength = layers;
        x.usage = MTLTextureUsageShaderRead;
        if (type == MTLTextureType2DMultisample) { x.sampleCount = 4; x.storageMode = MTLStorageModePrivate; x.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget; }
        id<MTLTexture> t = [d newTextureWithDescriptor:x];
        CHECK(t, "type %lu", type);
        CHECK(t.textureType == type && t.width == w && t.height == h && t.depth == depth && t.arrayLength == layers, "type %lu answers %lu %lux%lux%lu %lu", type, t.textureType, t.width, t.height, t.depth, t.arrayLength);
        return t;
    };
    void (^put)(id<MTLTexture>, NSUInteger, NSUInteger, MTLOrigin, float) = ^(id<MTLTexture> t, NSUInteger slice, NSUInteger level, MTLOrigin o, float v) {
        [t replaceRegion:MTLRegionMake3D(o.x, o.y, o.z, 1, 1, 1) mipmapLevel:level slice:slice withBytes:&v bytesPerRow:t.textureType == MTLTextureType1D || t.textureType == MTLTextureType1DArray ? 0 : 4
           bytesPerImage:t.textureType == MTLTextureType3D ? 4 : 0];
    };
    id<MTLTexture> a = make(MTLTextureType1D, 8, 1, 1, 1), b = make(MTLTextureType1DArray, 8, 1, 1, 2), c = make(MTLTextureType2DArray, 4, 4, 1, 3), t3 = make(MTLTextureType3D, 4, 4, 4, 1),
                   e = make(MTLTextureTypeCube, 4, 4, 1, 1), f = make(MTLTextureTypeCubeArray, 4, 4, 1, 2), m = make(MTLTextureType2DMultisample, 4, 4, 1, 1);
    put(a, 0, 0, MTLOriginMake(3, 0, 0), 1); put(b, 1, 0, MTLOriginMake(3, 0, 0), 2); put(c, 2, 0, MTLOriginMake(1, 2, 0), 3); put(t3, 0, 0, MTLOriginMake(1, 2, 3), 4);
    put(e, 4, 0, MTLOriginMake(1, 2, 0), 5); put(f, 10, 0, MTLOriginMake(1, 2, 0), 6);
    MTLTextureDescriptor *x = [MTLTextureDescriptor textureBufferDescriptorWithPixelFormat:MTLPixelFormatR32Float width:64 resourceOptions:MTLResourceStorageModeShared usage:MTLTextureUsageShaderRead];
    id<MTLTexture> g = [d newTextureWithDescriptor:x];
    CHECK(g && g.textureType == MTLTextureTypeTextureBuffer && g.width == 64, "texture buffer of the device");
    const float seven = 7;
    [g replaceRegion:MTLRegionMake1D(7, 1) mipmapLevel:0 withBytes:&seven bytesPerRow:4];
    float back = 0;
    [g getBytes:&back bytesPerRow:4 fromRegion:MTLRegionMake1D(7, 1) mipmapLevel:0];
    CHECK(back == 7, "texture buffer back %f", back);
    id<MTLBuffer> out = [d newBufferWithLength:64 options:0];
    compute(@"kinds", ^(id<MTLComputeCommandEncoder> enc) {
        id<MTLTexture> all[8] = {a, b, c, t3, e, f, g, m};
        [enc setTextures:all withRange:NSMakeRange(0, 8)];
        [enc setBuffer:out offset:0 atIndex:0];
    }, MTLSizeMake(1, 1, 1));
    const float *v = out.contents;
    for (int i = 0; i < 7; i++) CHECK(v[i] == i + 1, "kind %d read %f", i, v[i]);
    CHECK(v[7] == 4, "samples %f", v[7]);
    CHECK(m.sampleCount == 4, "sampleCount");
}

// ------------------------------------------------------------------------------------------------ views
static void views(void) {
    MTLTextureDescriptor *x = describe(MTLTextureType2DArray, MTLPixelFormatRGBA8Unorm, 8, 8);
    x.arrayLength = 3; x.mipmapLevelCount = 3; x.usage = MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView;
    id<MTLTexture> t = [d newTextureWithDescriptor:x];
    const uint8_t texel[4] = {10, 20, 30, 40};
    [t replaceRegion:MTLRegionMake2D(0, 0, 1, 1) mipmapLevel:1 slice:2 withBytes:texel bytesPerRow:4 bytesPerImage:0];
    [t replaceRegion:MTLRegionMake2D(0, 0, 1, 1) mipmapLevel:0 slice:0 withBytes:texel bytesPerRow:4 bytesPerImage:0];
    id<MTLTexture> u = [t newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Uint];
    CHECK(u && u.pixelFormat == MTLPixelFormatRGBA8Uint && u.textureType == MTLTextureType2DArray && u.arrayLength == 3 && u.mipmapLevelCount == 3, "format view");
    CHECK(u.parentTexture == t && u.parentRelativeLevel == 0 && u.parentRelativeSlice == 0 && u.width == 8, "format view's parent");
    printf("note: a view's usage 0x%lx, allocated %lu of %lu, rootResource %s\n", u.usage, u.allocatedSize, t.allocatedSize, u.rootResource == (id)t ? "parent" : u.rootResource ? "other" : "nil");
    CHECK(u.gpuResourceID._impl != 0 && u.gpuResourceID._impl != t.gpuResourceID._impl, "a view's own resource id");
    CHECK(rgba_at(u, 0, 0, 0, 0, 2) == 30, "view shares storage");
    id<MTLTexture> one = [t newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm textureType:MTLTextureType2D levels:NSMakeRange(1, 1) slices:NSMakeRange(2, 1)];
    CHECK(one && one.textureType == MTLTextureType2D && one.width == 4 && one.mipmapLevelCount == 1 && one.arrayLength == 1, "level and slice view");
    CHECK(one.parentRelativeLevel == 1 && one.parentRelativeSlice == 2 && one.parentTexture == t, "level and slice view's parent");
    id<MTLBuffer> out = [d newBufferWithLength:16 * 16 options:0];
    compute(@"read2d", ^(id<MTLComputeCommandEncoder> e) { [e setTexture:one atIndex:0]; [e setBuffer:out offset:0 atIndex:0]; }, MTLSizeMake(1, 1, 1));
    CHECK(fabsf(((float *)out.contents)[1] * 255 - 20) < 1, "level view read %f", ((float *)out.contents)[1] * 255);
    const MTLTextureSwizzleChannels sw = {MTLTextureSwizzleBlue, MTLTextureSwizzleOne, MTLTextureSwizzleZero, MTLTextureSwizzleRed};
    id<MTLTexture> mixed = [t newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm textureType:MTLTextureType2D levels:NSMakeRange(0, 1) slices:NSMakeRange(0, 1) swizzle:sw];
    CHECK(mixed, "swizzle view");
    MTLTextureSwizzleChannels got = mixed.swizzle;
    CHECK(!memcmp(&got, &sw, 4), "swizzle answered %d %d %d %d", got.red, got.green, got.blue, got.alpha);
    printf("note: a swizzled view's usage 0x%lx\n", mixed.usage);
    compute(@"read2d", ^(id<MTLComputeCommandEncoder> e) { [e setTexture:mixed atIndex:0]; [e setBuffer:out offset:0 atIndex:0]; }, MTLSizeMake(1, 1, 1));
    const float *f = out.contents;
    CHECK(fabsf(f[0] * 255 - 30) < 1 && f[1] == 1 && f[2] == 0 && fabsf(f[3] * 255 - 10) < 1, "swizzled read %f %f %f %f", f[0] * 255, f[1], f[2], f[3] * 255);
    id<MTLTexture> again = [mixed newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm];
    got = again.swizzle;
    printf("note: a view of a swizzled view has swizzle %d %d %d %d, parent is %s\n", got.red, got.green, got.blue, got.alpha, again.parentTexture == mixed ? "the view" : again.parentTexture == t ? "the root" : "other");
    // a cube of the array's slices
    x = describe(MTLTextureTypeCube, MTLPixelFormatRGBA8Unorm, 8, 8);
    x.usage = MTLTextureUsageShaderRead;
    id<MTLTexture> cube = [d newTextureWithDescriptor:x];
    id<MTLTexture> face = [cube newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm textureType:MTLTextureType2D levels:NSMakeRange(0, 1) slices:NSMakeRange(3, 1)];
    CHECK(face && face.parentRelativeSlice == 3, "a face of a cube");
    // swizzle of the descriptor
    x = describe(MTLTextureType2D, MTLPixelFormatRGBA8Unorm, 4, 4);
    x.usage = MTLTextureUsageShaderRead; x.swizzle = sw;
    id<MTLTexture> own = [d newTextureWithDescriptor:x];
    CHECK(own, "a swizzled texture");
    got = own.swizzle;
    CHECK(!memcmp(&got, &sw, 4), "its swizzle");
}

// ------------------------------------------------------------------------------------------------ textures of a buffer
static void of_buffers(void) {
    for (int storage = 0; storage < 2; storage++) @autoreleasepool {
        const NSUInteger w = 16, h = 8, pitch = 256;
        id<MTLBuffer> b = [d newBufferWithLength:pitch * h + 512 options:storage ? MTLResourceStorageModeManaged : MTLResourceStorageModeShared];
        memset(b.contents, 0, b.length);
        if (storage) [b didModifyRange:NSMakeRange(0, b.length)];
        MTLTextureDescriptor *x = describe(MTLTextureType2D, MTLPixelFormatRGBA8Unorm, w, h);
        x.storageMode = b.storageMode;
        CHECK([d minimumLinearTextureAlignmentForPixelFormat:MTLPixelFormatRGBA8Unorm] <= 256, "linear alignment");
        id<MTLTexture> t = [b newTextureWithDescriptor:x offset:512 bytesPerRow:pitch];
        CHECK(t, "texture of a buffer");
        if (!t) continue;
        CHECK(t.buffer == b && t.bufferOffset == 512 && t.bufferBytesPerRow == pitch && !t.parentTexture, "its buffer");
        printf("note: a buffer texture's allocated %lu (buffer %lu), rootResource %s, optimized %d\n", t.allocatedSize, b.allocatedSize, t.rootResource == (id)b ? "buffer" : t.rootResource ? "other" : "nil", t.allowGPUOptimizedContents);
        compute(@"pattern", ^(id<MTLComputeCommandEncoder> e) { [e setTexture:t atIndex:0]; }, MTLSizeMake(w, h, 1));
        if (storage) blit(^(id<MTLBlitCommandEncoder> e) { [e synchronizeResource:b]; });
        const uint8_t *p = (const uint8_t *)b.contents + 512 + 5 * pitch + 3 * 4;
        CHECK(p[0] == 3 && p[1] == 5 && p[2] == 8 && p[3] == 255, "the buffer sees the texture: %d %d %d %d", p[0], p[1], p[2], p[3]);
        uint8_t *mine = (uint8_t *)b.contents + 512 + 2 * pitch;
        mine[0] = 99;
        if (storage) [b didModifyRange:NSMakeRange(512 + 2 * pitch, 4)];
        CHECK(rgba_at(t, 0, 2, 0, 0, 0) == 99, "getBytes sees the buffer: %d", rgba_at(t, 0, 2, 0, 0, 0));
        id<MTLBuffer> out = [d newBufferWithLength:w * h * 16 options:0];
        compute(@"read2d", ^(id<MTLComputeCommandEncoder> e) { [e setTexture:t atIndex:0]; [e setBuffer:out offset:0 atIndex:0]; }, MTLSizeMake(w, h, 1));
        CHECK(fabsf(((float *)out.contents)[2 * w * 4] * 255 - 99) < 1, "a shader sees the buffer: %f", ((float *)out.contents)[2 * w * 4] * 255);
        // a texture buffer of a buffer
        x = [MTLTextureDescriptor textureBufferDescriptorWithPixelFormat:MTLPixelFormatR32Uint width:64 resourceOptions:b.resourceOptions usage:MTLTextureUsageShaderRead];
        id<MTLTexture> tb = [b newTextureWithDescriptor:x offset:0 bytesPerRow:256];
        CHECK(tb && tb.textureType == MTLTextureTypeTextureBuffer && tb.buffer == b, "texture buffer of a buffer");
    }
}

// ------------------------------------------------------------------------------------------------ blits
static void blits(void) {
    const NSUInteger n = 16;
    MTLTextureDescriptor *x = describe(MTLTextureType2DArray, MTLPixelFormatRGBA8Unorm, n, n);
    x.arrayLength = 2; x.mipmapLevelCount = 5; x.storageMode = MTLStorageModePrivate; x.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
    id<MTLTexture> a = [d newTextureWithDescriptor:x], b = [d newTextureWithDescriptor:x], c = [d newTextureWithDescriptor:x];
    static uint8_t in[16 * 16 * 4];
    fill(in, sizeof in, 3);
    id<MTLBuffer> src = [d newBufferWithBytes:in length:sizeof in options:0];
    id<MTLBuffer> out = [d newBufferWithLength:4 * sizeof in options:0];
    blit(^(id<MTLBlitCommandEncoder> e) {
        [e copyFromBuffer:src sourceOffset:0 sourceBytesPerRow:n * 4 sourceBytesPerImage:sizeof in sourceSize:MTLSizeMake(n, n, 1) toTexture:a destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
        [e copyFromBuffer:src sourceOffset:0 sourceBytesPerRow:n * 4 sourceBytesPerImage:sizeof in sourceSize:MTLSizeMake(n, n, 1) toTexture:a destinationSlice:1 destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0) options:MTLBlitOptionNone];
        [e generateMipmapsForTexture:a];
        [e copyFromTexture:a toTexture:b];
        [e copyFromTexture:b sourceSlice:1 sourceLevel:0 toTexture:c destinationSlice:0 destinationLevel:0 sliceCount:1 levelCount:5];
        [e copyFromTexture:a sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(4, 4, 0) sourceSize:MTLSizeMake(8, 8, 1) toTexture:c destinationSlice:1 destinationLevel:0 destinationOrigin:MTLOriginMake(2, 2, 0)];
        [e copyFromTexture:c sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(n, n, 1) toBuffer:out destinationOffset:0 destinationBytesPerRow:n * 4 destinationBytesPerImage:sizeof in];
        [e copyFromTexture:c sourceSlice:1 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(n, n, 1) toBuffer:out destinationOffset:sizeof in destinationBytesPerRow:n * 4 destinationBytesPerImage:sizeof in options:MTLBlitOptionNone];
        [e copyFromTexture:c sourceSlice:0 sourceLevel:4 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(1, 1, 1) toBuffer:out destinationOffset:2 * sizeof in destinationBytesPerRow:4 destinationBytesPerImage:4];
        [e optimizeContentsForCPUAccess:a];
        [e optimizeContentsForGPUAccess:a];
        [e optimizeContentsForCPUAccess:a slice:0 level:0];
        [e optimizeContentsForGPUAccess:a slice:0 level:0];
        [e fillBuffer:out range:NSMakeRange(3 * sizeof in, 8) value:0x5a];
    });
    const uint8_t *o = out.contents;
    CHECK(!memcmp(o, in, sizeof in), "buffer, texture, texture, levels, buffer");
    CHECK(!memcmp(o + sizeof in + (2 * n + 2) * 4, in + (4 * n + 4) * 4, 8 * 4), "a region copy");
    // a 1 x 1 level is near the mean of the texture
    unsigned sum = 0;
    for (NSUInteger i = 0; i < n * n; i++) sum += in[i * 4];
    CHECK(abs((int)o[2 * sizeof in] - (int)(sum / (n * n))) <= 6, "mipmap %d, mean %u", o[2 * sizeof in], sum / (n * n));
    CHECK(o[3 * sizeof in] == 0x5a && o[3 * sizeof in + 7] == 0x5a && o[3 * sizeof in + 8] == 0, "fill");
}

// ------------------------------------------------------------------------------------------------ IOSurface
static IOSurfaceRef surface(int w, int h, unsigned bytes, unsigned format) {
    NSDictionary *p = @{(id)kIOSurfaceWidth: @(w), (id)kIOSurfaceHeight: @(h), (id)kIOSurfaceBytesPerElement: @(bytes), (id)kIOSurfacePixelFormat: @(format),
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
                        (id)kIOSurfaceIsGlobal: @YES};
#pragma clang diagnostic pop
    return IOSurfaceCreate((CFDictionaryRef)p);
}
// Another process: reads one texel of the surface with the CPU.
static int child(const char *id_, const char *x, const char *y) {
    IOSurfaceRef s = IOSurfaceLookup((IOSurfaceID)strtoul(id_, NULL, 10));
    if (!s) { printf("child: no surface\n"); return 1; }
    IOSurfaceLock(s, kIOSurfaceLockReadOnly, NULL);
    const uint8_t *p = (uint8_t *)IOSurfaceGetBaseAddress(s) + atoi(y) * IOSurfaceGetBytesPerRow(s) + atoi(x) * 4;
    printf("child: %d %d %d %d\n", p[0], p[1], p[2], p[3]);
    const int ok = p[0] == atoi(x) + atoi(y) && p[1] == atoi(y) && p[2] == atoi(x) && p[3] == 255;       // BGRA of the pattern
    IOSurfaceUnlock(s, kIOSurfaceLockReadOnly, NULL);
    return ok ? 0 : 1;
}
static void surfaces(const char *self_) {
    const int w = 100, h = 60;
    IOSurfaceRef s = surface(w, h, 4, 'BGRA');
    MTLTextureDescriptor *x = describe(MTLTextureType2D, MTLPixelFormatBGRA8Unorm, w, h);
    x.storageMode = d.hasUnifiedMemory ? MTLStorageModeShared : MTLStorageModeManaged;
    id<MTLTexture> t = [d newTextureWithDescriptor:x iosurface:s plane:0];
    CHECK(t, "IOSurface texture (bytes per row %zu, alloc %zu)", IOSurfaceGetBytesPerRow(s), IOSurfaceGetAllocSize(s));
    if (!t) return;
    CHECK(t.iosurface == s && t.iosurfacePlane == 0 && !t.buffer && t.width == w && t.height == h, "its properties");
    printf("note: IOSurface texture storage %lu, allocated %lu (surface %zu), usage 0x%lx, bufferBytesPerRow %lu\n", t.storageMode, t.allocatedSize, IOSurfaceGetAllocSize(s), t.usage, t.bufferBytesPerRow);
    compute(@"pattern", ^(id<MTLComputeCommandEncoder> e) { [e setTexture:t atIndex:0]; }, MTLSizeMake(w, h, 1));
    // no synchronize: what reads an IOSurface does not know of Metal
    IOSurfaceLock(s, kIOSurfaceLockReadOnly, NULL);
    const uint8_t *p = (uint8_t *)IOSurfaceGetBaseAddress(s) + 7 * IOSurfaceGetBytesPerRow(s) + 9 * 4;
    CHECK(p[0] == 16 && p[1] == 7 && p[2] == 9 && p[3] == 255, "the CPU sees the GPU's writes: %d %d %d %d", p[0], p[1], p[2], p[3]);
    IOSurfaceUnlock(s, kIOSurfaceLockReadOnly, NULL);
    char id_[16];
    snprintf(id_, sizeof id_, "%u", IOSurfaceGetID(s));
    char *args[] = {(char *)self_, "child", id_, "9", "7", NULL};
    pid_t pid = 0;
    int status = -1;
    fflush(stdout);
    if (posix_spawn(&pid, self_, NULL, NULL, args, environ) == 0) waitpid(pid, &status, 0);
    CHECK(status == 0, "another process sees the GPU's writes (status %d)", status);
    // the CPU writes, a shader reads
    IOSurfaceLock(s, 0, NULL);
    ((uint8_t *)IOSurfaceGetBaseAddress(s))[2] = 123;       // red of the first texel
    IOSurfaceUnlock(s, 0, NULL);
    id<MTLBuffer> out = [d newBufferWithLength:w * h * 16 options:0];
    compute(@"read2d", ^(id<MTLComputeCommandEncoder> e) { [e setTexture:t atIndex:0]; [e setBuffer:out offset:0 atIndex:0]; }, MTLSizeMake(w, h, 1));
    CHECK(fabsf(((float *)out.contents)[0] * 255 - 123) < 1, "a shader sees the CPU's writes: %f", ((float *)out.contents)[0] * 255);
    CHECK(rgba_at(t, 0, 0, 0, 0, 2) == 123, "getBytes of it %d", rgba_at(t, 0, 0, 0, 0, 2));
    // two textures over one surface
    id<MTLTexture> u = [d newTextureWithDescriptor:x iosurface:s plane:0];
    CHECK(u, "a second texture over the surface");
    IOSurfaceLock(s, 0, NULL);
    memset(IOSurfaceGetBaseAddress(s), 0, IOSurfaceGetBytesPerRow(s) * h);
    IOSurfaceUnlock(s, 0, NULL);
    compute(@"pattern", ^(id<MTLComputeCommandEncoder> e) { [e setTexture:u atIndex:0]; }, MTLSizeMake(w, h, 1));
    CHECK(rgba_at(t, 9, 7, 0, 0, 1) == 7, "the first sees what went through the second: %d", rgba_at(t, 9, 7, 0, 0, 1));
    CFRelease(s);
    // planes
    NSDictionary *p420 = @{(id)kIOSurfaceWidth: @64, (id)kIOSurfaceHeight: @32, (id)kIOSurfacePixelFormat: @((uint32_t)'420v'), (id)kIOSurfaceAllocSize: @8192,
        (id)kIOSurfacePlaneInfo: @[@{(id)kIOSurfacePlaneWidth: @64, (id)kIOSurfacePlaneHeight: @32, (id)kIOSurfacePlaneBytesPerRow: @64, (id)kIOSurfacePlaneOffset: @0, (id)kIOSurfacePlaneBytesPerElement: @1},
                                   @{(id)kIOSurfacePlaneWidth: @32, (id)kIOSurfacePlaneHeight: @16, (id)kIOSurfacePlaneBytesPerRow: @64, (id)kIOSurfacePlaneOffset: @2048, (id)kIOSurfacePlaneBytesPerElement: @2}]};
    IOSurfaceRef y = IOSurfaceCreate((CFDictionaryRef)p420);
    id<MTLTexture> chroma = [d newTextureWithDescriptor:describe(MTLTextureType2D, MTLPixelFormatRG8Unorm, 32, 16) iosurface:y plane:1];
    CHECK(chroma && chroma.iosurfacePlane == 1, "a second plane");
    if (chroma) {
        compute(@"pattern", ^(id<MTLComputeCommandEncoder> e) { [e setTexture:chroma atIndex:0]; }, MTLSizeMake(32, 16, 1));
        printf("note: planes %zu, offset %zu, %zu bytes a row, alloc %zu\n", IOSurfaceGetPlaneCount(y), (size_t)((uint8_t *)IOSurfaceGetBaseAddressOfPlane(y, 1) - (uint8_t *)IOSurfaceGetBaseAddress(y)),
               IOSurfaceGetBytesPerRowOfPlane(y, 1), IOSurfaceGetAllocSize(y));
        IOSurfaceLock(y, kIOSurfaceLockReadOnly, NULL);
        const uint8_t *c = (uint8_t *)IOSurfaceGetBaseAddressOfPlane(y, 1) + 3 * IOSurfaceGetBytesPerRowOfPlane(y, 1) + 5 * 2;
        CHECK(c[0] == 5 && c[1] == 3, "the plane: %d %d", c[0], c[1]);
        IOSurfaceUnlock(y, kIOSurfaceLockReadOnly, NULL);
    }
    CFRelease(y);
}

// ------------------------------------------------------------------------------------------------ heaps and fences
static void heaps(void) {
    MTLTextureDescriptor *x = describe(MTLTextureType2D, MTLPixelFormatRGBA8Unorm, 64, 64);
    x.storageMode = MTLStorageModePrivate;
    const MTLSizeAndAlign ts = [d heapTextureSizeAndAlignWithDescriptor:x], bs = [d heapBufferSizeAndAlignWithLength:1000 options:MTLResourceStorageModePrivate];
    CHECK(ts.size >= 64 * 64 * 4 && ts.align && bs.size >= 1000 && bs.align, "sizes %lu/%lu %lu/%lu", ts.size, ts.align, bs.size, bs.align);
    printf("note: heap sizes: texture %lu/%lu, buffer of 1000 %lu/%lu\n", ts.size, ts.align, bs.size, bs.align);
    MTLHeapDescriptor *hd = [MTLHeapDescriptor new];
    hd.size = 1 << 20; hd.storageMode = MTLStorageModePrivate;
    id<MTLHeap> h = [d newHeapWithDescriptor:hd];
    CHECK(h && h.device == d, "heap");
    if (!h) return;
    h.label = @"h";
    CHECK([h.label isEqual:@"h"] && h.size >= 1 << 20 && h.storageMode == MTLStorageModePrivate && h.type == MTLHeapTypeAutomatic, "heap properties");
    printf("note: heap size %lu, used %lu, allocated %lu, max %lu, hazard %lu, options 0x%lx\n", h.size, h.usedSize, h.currentAllocatedSize, [h maxAvailableSizeWithAlignment:256], h.hazardTrackingMode, h.resourceOptions);
    CHECK(h.usedSize == 0 && [h maxAvailableSizeWithAlignment:256] >= (1 << 20) - 256, "an empty heap");
    @autoreleasepool {
        id<MTLTexture> t = [h newTextureWithDescriptor:x];
        id<MTLBuffer> b = [h newBufferWithLength:1000 options:MTLResourceStorageModePrivate];
        CHECK(t && b && t.heap == h && b.heap == h, "resources of a heap");
        CHECK(h.usedSize >= ts.size + 1000 && [h maxAvailableSizeWithAlignment:256] <= h.size - h.usedSize, "used %lu", h.usedSize);
        printf("note: texture at %lu, buffer at %lu, used %lu, hazard %lu\n", t.heapOffset, b.heapOffset, h.usedSize, t.hazardTrackingMode);
        CHECK(t.hazardTrackingMode == MTLHazardTrackingModeUntracked && !t.isAliasable && !b.isAliasable, "heap resource properties");
        CHECK(![h newBufferWithLength:2 << 20 options:MTLResourceStorageModePrivate], "a buffer larger than the heap");
        const NSUInteger used = h.usedSize;
        [b makeAliasable];
        CHECK(b.isAliasable && h.usedSize < used, "aliasable");
    }
    CHECK(h.usedSize == 0, "used after release %lu", h.usedSize);

    // a heap's contents, and work through argument buffers with useHeap and fences. Shared heaps are Apple's GPUs' and the plug-in's; other Macs' devices take private ones only.
    const BOOL shared = [d supportsFamily:MTLGPUFamilyApple1] || [NSStringFromClass([d class]) hasPrefix:@"RedNavi"] || getenv("RN_TEST_SHARED_HEAP");
    hd.storageMode = shared ? MTLStorageModeShared : MTLStorageModePrivate;
    const MTLResourceOptions in_heap = shared ? MTLResourceStorageModeShared : MTLResourceStorageModePrivate;
    printf("note: the heap of the contents is %s\n", shared ? "shared" : "private");
    id<MTLHeap> sh = [d newHeapWithDescriptor:hd];
    CHECK(sh, "heap for contents");
    if (sh) {
        id<MTLBuffer> v = [sh newBufferWithLength:4096 options:in_heap];
        CHECK(v && v.gpuAddress && (!shared || v.contents), "a heap's buffer");
        MTLTextureDescriptor *y = describe(MTLTextureType2D, MTLPixelFormatRGBA8Unorm, 2, 2);
        y.storageMode = hd.storageMode; y.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> t = [sh newTextureWithDescriptor:y];
        CHECK(t, "a heap's texture");
        const uint8_t texels[16] = {0, 0, 0, 0, 51, 0, 0, 255, 0, 0, 0, 0, 0, 0, 0, 0};
        id<MTLBuffer> staging = [d newBufferWithBytes:texels length:sizeof texels options:0];
        if (shared) [t replaceRegion:MTLRegionMake2D(0, 0, 2, 2) mipmapLevel:0 withBytes:texels bytesPerRow:8];
        uint32_t counting[1024];
        for (int i = 0; i < 1024; i++) counting[i] = i;
        id<MTLBuffer> numbers = [d newBufferWithBytes:counting length:sizeof counting options:0], result = [d newBufferWithLength:sizeof counting options:0];
        id<MTLFence> f = [d newFence];
        CHECK(f && f.device == d, "fence");
        f.label = @"f";
        id<MTLComputePipelineState> twice = pipeline(@"twice"), args = pipeline(@"arguments");
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.supportArgumentBuffers = YES;
        id<MTLSamplerState> s = [d newSamplerStateWithDescriptor:sd];
        id<MTLBuffer> ab = [d newBufferWithLength:24 options:0], out = [d newBufferWithLength:16 options:0];
        struct { MTLResourceID t, s; uint64_t b; } a = {t.gpuResourceID, s.gpuResourceID, v.gpuAddress};
        memcpy(ab.contents, &a, sizeof a);
        id<MTLCommandBuffer> c = [q commandBuffer];
        id<MTLBlitCommandEncoder> be = [c blitCommandEncoder];
        [be copyFromBuffer:numbers sourceOffset:0 toBuffer:v destinationOffset:0 size:sizeof counting];
        if (!shared) [be copyFromBuffer:staging sourceOffset:0 sourceBytesPerRow:8 sourceBytesPerImage:16 sourceSize:MTLSizeMake(2, 2, 1) toTexture:t destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
        [be updateFence:f];
        [be endEncoding];
        id<MTLComputeCommandEncoder> e = [c computeCommandEncoder];
        [e waitForFence:f];
        [e useHeap:sh];
        [e setComputePipelineState:twice];
        [e setBuffer:v offset:0 atIndex:0];
        [e dispatchThreads:MTLSizeMake(1024, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
        [e updateFence:f];
        [e endEncoding];
        e = [c computeCommandEncoder];
        [e waitForFence:f];
        [e useHeaps:&sh count:1];
        [e useResource:t usage:MTLResourceUsageRead];
        [e setComputePipelineState:args];
        [e setBuffer:ab offset:0 atIndex:0];
        [e setBuffer:out offset:0 atIndex:1];
        [e dispatchThreads:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
        [e updateFence:f];
        [e endEncoding];
        be = [c blitCommandEncoder];
        [be waitForFence:f];
        [be copyFromBuffer:v sourceOffset:0 toBuffer:result destinationOffset:0 size:sizeof counting];
        [be endEncoding];
        finish(c);
        CHECK(((uint32_t *)result.contents)[0] == 1 && ((uint32_t *)result.contents)[1000] == 2001, "heap buffer: %u %u", ((uint32_t *)result.contents)[0], ((uint32_t *)result.contents)[1000]);
        if (shared) CHECK(((uint32_t *)v.contents)[1000] == 2001, "heap buffer's contents");
        const float *r = out.contents;
        CHECK(fabsf(r[0] - 1.2f) < 0.01 && fabsf(r[3] - 2.0f) < 0.01, "argument buffer: %f %f", r[0], r[3]);
    }

    // placement: resources at the caller's offsets, over one another
    hd.storageMode = MTLStorageModePrivate; hd.type = MTLHeapTypePlacement;
    id<MTLHeap> p = [d newHeapWithDescriptor:hd];
    CHECK(p && p.type == MTLHeapTypePlacement, "placement heap");
    if (p) {
        id<MTLBuffer> one = [p newBufferWithLength:4096 options:MTLResourceStorageModePrivate offset:65536], two = [p newBufferWithLength:4096 options:MTLResourceStorageModePrivate offset:65536];
        CHECK(one && two && one.heapOffset == 65536 && two.heapOffset == 65536 && one.heap == p, "aliasing buffers");
        id<MTLTexture> t = [p newTextureWithDescriptor:x offset:0];
        CHECK(t && t.heapOffset == 0 && t.heap == p, "a placed texture");
        printf("note: placement heap used %lu, max %lu\n", p.usedSize, [p maxAvailableSizeWithAlignment:256]);
        id<MTLBuffer> back = [d newBufferWithLength:4096 options:0];
        blit(^(id<MTLBlitCommandEncoder> e) {
            [e fillBuffer:one range:NSMakeRange(0, 4096) value:7];
            [e copyFromBuffer:two sourceOffset:0 toBuffer:back destinationOffset:0 size:4096];
        });
        CHECK(((uint8_t *)back.contents)[100] == 7, "one buffer's bytes are the other's: %d", ((uint8_t *)back.contents)[100]);
        [t makeAliasable];
        CHECK(t.isAliasable, "aliasable texture");
    }
}

// QuartzCore's textures over its own memory: neither the first texel nor the rows need be aligned, the mip levels the descriptor names are not there, and the memory changes between uses.
@protocol RNTiled
- (id<MTLTexture>)newTiledTextureWithDescriptor:(MTLTextureDescriptor *)x offset:(NSUInteger)o bytesPerRow:(NSUInteger)r;
- (id<MTLTexture>)newTiledTextureWithBytesNoCopy:(void *)p length:(NSUInteger)n descriptor:(MTLTextureDescriptor *)x offset:(NSUInteger)o bytesPerRow:(NSUInteger)r;
- (id<MTLTexture>)newTiledTextureWithBytesNoCopy:(void *)p length:(NSUInteger)n deallocator:(void (^)(void *, NSUInteger))gone descriptor:(MTLTextureDescriptor *)x offset:(NSUInteger)o bytesPerRow:(NSUInteger)r;
@end
static void client_storage(void) {
    const NSUInteger w = 37, h = 19, row = w * 4 + 12, offset = 52, n = offset + row * h;
    uint8_t *raw = valloc(65536);
    uint8_t *bytes = raw + 1236;
    // As WindowServer has its clients' images: the writer's mapping is another one, and this one cannot be written.
    char name[] = "/tmp/rn-client-XXXXXX";
    const int f = mkstemp(name);
    unlink(name); ftruncate(f, 65536);
    uint8_t *writer = mmap(NULL, 65536, PROT_READ | PROT_WRITE, MAP_SHARED, f, 0), *reader = mmap(NULL, 65536, PROT_READ, MAP_SHARED, f, 0);
    close(f);
    __block int gone = 0;
    id<MTLBuffer> b = [d newBufferWithLength:n options:MTLResourceStorageModeShared], back = [d newBufferWithLength:w * h * 4 options:MTLResourceStorageModeShared];
    MTLTextureDescriptor *x = describe(MTLTextureType2D, MTLPixelFormatBGRA8Unorm, w, h);
    x.mipmapLevelCount = 6; x.usage = MTLTextureUsageShaderRead; x.storageMode = MTLStorageModeShared;
    @autoreleasepool {
        id<MTLTexture> t[4] = {[(id<RNTiled>)b newTiledTextureWithDescriptor:x offset:offset bytesPerRow:row],
                               [(id<RNTiled>)d newTiledTextureWithBytesNoCopy:bytes length:n descriptor:x offset:offset bytesPerRow:row],
                               [(id<RNTiled>)d newTiledTextureWithBytesNoCopy:bytes length:n deallocator:^(void *p, NSUInteger l) { gone += p == bytes && l == n; } descriptor:x offset:offset bytesPerRow:row],
                               [(id<RNTiled>)d newTiledTextureWithBytesNoCopy:reader + 1236 length:n deallocator:^(void *p, NSUInteger l) { gone += p == reader + 1236 && l == n; } descriptor:x offset:offset bytesPerRow:row]};
        for (int i = 0; i < 4; i++) for (unsigned seed = 1; seed < 3; seed++) {
            CHECK(t[i], "client storage %d", i);
            if (!t[i]) break;
            id<MTLTexture> one = t[i];
            uint8_t *from = i == 3 ? writer + 1236 : i ? bytes : b.contents;
            fill(from, n, seed);
            blit(^(id<MTLBlitCommandEncoder> e) {
                [e copyFromTexture:one sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(w, h, 1) toBuffer:back destinationOffset:0 destinationBytesPerRow:w * 4 destinationBytesPerImage:0];
            });
            NSUInteger wrong = 0;
            for (NSUInteger y = 0; y < h; y++) wrong += memcmp((uint8_t *)back.contents + y * w * 4, from + offset + y * row, w * 4) != 0;
            CHECK(!wrong, "client storage %d, use %u: %lu rows differ", i, seed, wrong);
        }
    }
    for (int i = 0; i < 200 && gone < 2; i++) usleep(10000);
    CHECK(gone == 2, "the caller's memory given back %d times", gone);
    munmap(writer, 65536); munmap(reader, 65536);
    free(raw);
}

int main(int argc, char **argv) {
    @autoreleasepool {
        if (argc >= 5 && !strcmp(argv[1], "child")) return child(argv[2], argv[3], argv[4]);
        if (argc < 2) return 2;
        setvbuf(stdout, NULL, _IOLBF, 0);
        d = MTLCreateSystemDefaultDevice();
        printf("device: %s (%s)\n", d.name.UTF8String, class_getName([d class]));
        if (!d) return 2;
        q = [d newCommandQueue];
        NSError *e = nil;
        lib = [d newLibraryWithURL:[NSURL fileURLWithPath:@(argv[1])] error:&e];
        CHECK(lib, "library: %s", e.localizedDescription.UTF8String);
        const struct { const char *name; void (*f)(void); } parts[] = {{"properties", properties}, {"cpu access", access_}, {"shaders", shaders}, {"samplers", samplers},
            {"types", types}, {"views", views}, {"of buffers", of_buffers}, {"blits", blits}, {"heaps", heaps}, {"client storage", client_storage}};
        for (size_t i = 0; i < sizeof parts / sizeof *parts; i++) @autoreleasepool { printf("-- %s\n", parts[i].name); parts[i].f(); }
        printf("-- IOSurface\n");
        surfaces(argv[0]);
        printf(bad ? "%d FAILED\n" : "all passed\n", bad);
        return bad != 0;
    }
}
