// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Helemen7

// Render and mesh pipeline states and depth-stencil states. Metal's enums go to the runtime by value: it refuses the ones it does not take.
#import "rt.h"

// A descriptor as the runtime takes it, with what its pointers point at.
@interface RNRenderDescription : NSObject {
@public
    rn_rt_render_desc d;
    rn_rt_vertex_attribute attributes[31];
    rn_rt_vertex_layout layouts[31];
    NSMutableArray *held;
    NSMutableDictionary<NSString *, RedNaviMTLFunction *> *functions;      // by stage, for the reflection
    BOOL indirect;      // supportIndirectCommandBuffers
}
@end
@implementation RNRenderDescription
- (instancetype)init {
    if (!(self = [super init])) return nil;
    held = [NSMutableArray new]; functions = [NSMutableDictionary new];
    d.sample_count = 1; d.rasterization = 1; d.max_amplification = 1;
    d.tess_max_factor = 16; d.tess_partition = MTLTessellationPartitionModePow2;
    return self;
}
// A function of the descriptor into `out`; NO for a function of another device.
- (BOOL)add:(id<MTLFunction>)function as:(NSString *)stage to:(rn_rt_function *)out device:(id<MTLDevice>)dev {
    if (!function) return YES;
    RedNaviMTLFunction *f = rn_own_function(function, dev);
    if (!f) return NO;
    *out = rn_describe_function(f, held);
    functions[stage] = f;
    return YES;
}
- (void)colors:(MTLRenderPipelineColorAttachmentDescriptorArray *)a {
    for (NSUInteger i = 0; i < 8; i++) {
        MTLRenderPipelineColorAttachmentDescriptor *c = a[i];
        if (c.pixelFormat == MTLPixelFormatInvalid) continue;
        d.color[i] = (rn_rt_color){rn_u32(c.pixelFormat), c.blendingEnabled, rn_u32(c.sourceRGBBlendFactor), rn_u32(c.destinationRGBBlendFactor), rn_u32(c.rgbBlendOperation),
            rn_u32(c.sourceAlphaBlendFactor), rn_u32(c.destinationAlphaBlendFactor), rn_u32(c.alphaBlendOperation), rn_u32(c.writeMask)};
    }
}
- (void)vertices:(MTLVertexDescriptor *)v {
    if (!v) return;
    uint32_t na = 0, nl = 0, seen = 0;
    for (NSUInteger i = 0; i < 31; i++) {
        MTLVertexAttributeDescriptor *a = v.attributes[i];
        if (a.format == MTLVertexFormatInvalid) continue;
        attributes[na++] = (rn_rt_vertex_attribute){(uint32_t)i, rn_u32(a.format), rn_u32(a.offset), rn_u32(a.bufferIndex)};
        if (a.bufferIndex >= 31 || (seen & (1u << a.bufferIndex))) continue;
        seen |= 1u << a.bufferIndex;
        MTLVertexBufferLayoutDescriptor *l = v.layouts[a.bufferIndex];
        layouts[nl++] = (rn_rt_vertex_layout){rn_u32(a.bufferIndex), l.stride == NSUIntegerMax ? UINT32_MAX : rn_u32(l.stride), rn_u32(l.stepFunction), rn_u32(l.stepRate)};
    }
    d.attributes = attributes; d.nattributes = na; d.layouts = layouts; d.nlayouts = nl;
}
@end

static NSError *rn_pipeline_error(NSString *what) {
    return [NSError errorWithDomain:MTLLibraryErrorDomain code:MTLLibraryErrorUnsupported userInfo:@{NSLocalizedDescriptionKey: what}];
}

// MTLRenderPipelineDescriptor's private properties, which OpenGL on Metal sets; all zero (Metal's defaults) where none is away from its default.
static rn_rt_private_state rn_private_state(id desc) {
    uint64_t (^read)(NSString *, uint64_t) = ^uint64_t(NSString *key, uint64_t other) {
        NSString *is = [NSString stringWithFormat:@"is%@%@", [key substringToIndex:1].uppercaseString, [key substringFromIndex:1]];       // a BOOL's getter
        return [desc respondsToSelector:NSSelectorFromString(key)] || [desc respondsToSelector:NSSelectorFromString(is)] ? [[desc valueForKey:key] unsignedLongLongValue] : other;
    };
    rn_rt_private_state s = {0};
    s.open_gl = read(@"openGLModeEnabled", 0) != 0;
    s.alpha_test = read(@"alphaTestEnabled", 0) != 0; s.alpha_function = (uint32_t)read(@"alphaTestFunction", 0);
    s.logic_operation_enabled = read(@"logicOperationEnabled", 0) != 0; s.logic_operation = (uint32_t)read(@"logicOperation", 0);
    s.point_smooth = read(@"pointSmoothEnabled", 0) != 0;
    s.sample_coverage = [desc respondsToSelector:NSSelectorFromString(@"sampleCoverage")] ? [[desc valueForKey:@"sampleCoverage"] floatValue] : 1;
    s.sample_mask = read(@"sampleMask", ~0ull);
    s.set = s.open_gl || s.alpha_test || s.logic_operation_enabled || s.point_smooth || s.sample_coverage != 1 || s.sample_mask != ~0ull;
    if (!s.set) s = (rn_rt_private_state){0};
    return s;
}

// The description of a MTLRenderPipelineDescriptor or a MTLMeshRenderPipelineDescriptor; nil with the reason.
static RNRenderDescription *rn_describe(id<MTLDevice> dev, id desc, NSError **error) {
    RNRenderDescription *r = [RNRenderDescription new];
    BOOL own = YES;
    if ([desc isKindOfClass:NSClassFromString(@"MTLMeshRenderPipelineDescriptor")]) {
        if (@available(macOS 13.0, *)) {
            MTLMeshRenderPipelineDescriptor *x = desc;
            own = x.meshFunction && [r add:x.meshFunction as:@"mesh" to:&r->d.mesh device:dev] && [r add:x.objectFunction as:@"object" to:&r->d.object device:dev] && [r add:x.fragmentFunction as:@"fragment" to:&r->d.fragment device:dev];
            [r colors:x.colorAttachments];
            r->d.depth_format = rn_u32(x.depthAttachmentPixelFormat); r->d.stencil_format = rn_u32(x.stencilAttachmentPixelFormat);
            r->d.sample_count = rn_u32(x.rasterSampleCount); r->d.alpha_to_coverage = x.alphaToCoverageEnabled; r->d.alpha_to_one = x.alphaToOneEnabled;
            r->d.rasterization = x.rasterizationEnabled; r->d.max_amplification = rn_u32(x.maxVertexAmplificationCount);
            r->d.payload_length = rn_u32(x.payloadMemoryLength); r->d.max_object_threads = rn_u32(x.maxTotalThreadsPerObjectThreadgroup);
            r->d.max_mesh_threads = rn_u32(x.maxTotalThreadsPerMeshThreadgroup); r->d.max_mesh_groups = rn_u32(x.maxTotalThreadgroupsPerMeshGrid);
        } else own = NO;
    } else {
        MTLRenderPipelineDescriptor *x = desc;
        own = x.vertexFunction && [r add:x.vertexFunction as:@"vertex" to:&r->d.vertex device:dev] && [r add:x.fragmentFunction as:@"fragment" to:&r->d.fragment device:dev];
        [r colors:x.colorAttachments];
        [r vertices:x.vertexDescriptor];
        if (@available(macOS 12.0, *)) own = own && rn_link(&r->d.vertex, x.vertexLinkedFunctions, dev, r->held) && (!x.fragmentFunction || rn_link(&r->d.fragment, x.fragmentLinkedFunctions, dev, r->held));
        r->d.depth_format = rn_u32(x.depthAttachmentPixelFormat); r->d.stencil_format = rn_u32(x.stencilAttachmentPixelFormat);
        r->d.sample_count = rn_u32(x.rasterSampleCount); r->d.alpha_to_coverage = x.alphaToCoverageEnabled; r->d.alpha_to_one = x.alphaToOneEnabled;
        r->d.rasterization = x.rasterizationEnabled; r->d.topology = rn_u32(x.inputPrimitiveTopology); r->d.max_amplification = rn_u32(x.maxVertexAmplificationCount);
        r->d.tess_max_factor = rn_u32(x.maxTessellationFactor); r->d.tess_partition = rn_u32(x.tessellationPartitionMode);
        r->d.tess_factor_format = rn_u32(x.tessellationFactorFormat); r->d.tess_step_function = rn_u32(x.tessellationFactorStepFunction);
        r->d.tess_winding = rn_u32(x.tessellationOutputWindingOrder); r->d.tess_index_type = rn_u32(x.tessellationControlPointIndexType);
        r->d.tess_factor_scale = x.tessellationFactorScaleEnabled;
        r->d.private_state = rn_private_state(x);
    }
    r->indirect = [desc respondsToSelector:@selector(supportIndirectCommandBuffers)] && [[desc valueForKey:@"supportIndirectCommandBuffers"] boolValue];
    if (own) return r;
    if (error) *error = rn_pipeline_error(@"no vertex or mesh function, or a function that is not from this device's libraries");
    return nil;
}

@implementation RedNaviMTLRenderPipelineState {
@public
    RNRenderDescription *description_;      // for the reflection
    RNWrites writes[4];
    dispatch_once_t writesOnce;
    id<MTLDevice> dev;
    NSString *label;
}
- (void)dealloc { rn_rt_render_pipeline_free(p); }
- (id<MTLDevice>)device { return dev; }
- (NSString *)label { return label; }
- (RNWrites)textureWrites:(int)stage {
    dispatch_once(&writesOnce, ^{
        MTLRenderPipelineReflection *r = self.reflection;
        NSArray *all[4] = {r.vertexBindings, r.fragmentBindings, r.objectBindings, r.meshBindings};
        for (int i = 0; i < 4; i++) self->writes[i] = rn_texture_writes(r ? all[i] : nil);
    });
    return writes[stage];
}
- (NSData *)archiveKey { return rn_render_key(&description_->d); }
- (MTLRenderPipelineReflection *)reflection { return rn_render_reflection(rn_rt_render_reflection(&description_->d), description_->functions); }
- (MTLSize)requiredThreadsPerTileThreadgroup { return MTLSizeMake(0, 0, 0); }
- (MTLSize)requiredThreadsPerObjectThreadgroup { return MTLSizeMake(0, 0, 0); }
- (MTLSize)requiredThreadsPerMeshThreadgroup { return MTLSizeMake(0, 0, 0); }
- (NSUInteger)maxTotalThreadsPerThreadgroup { return 0; }
- (BOOL)threadgroupSizeMatchesTileSize { return NO; }
- (NSUInteger)imageblockSampleLength { return 0; }
- (NSUInteger)imageblockMemoryLengthForDimensions:(MTLSize)s { return 0; }
- (BOOL)supportIndirectCommandBuffers { return description_->indirect; }
- (NSUInteger)maxTotalThreadsPerObjectThreadgroup { return 1024; }
- (NSUInteger)maxTotalThreadsPerMeshThreadgroup { return 1024; }
- (NSUInteger)objectThreadExecutionWidth { return 64; }
- (NSUInteger)meshThreadExecutionWidth { return 64; }
- (NSUInteger)maxTotalThreadgroupsPerMeshGrid { return 1u << 22; }
- (MTLShaderValidation)shaderValidation { return MTLShaderValidationDisabled; }
- (NSUInteger)allocatedSize { return 0; }
- (MTLResourceID)gpuResourceID { return (MTLResourceID){0}; }
@end

// reflection: asked for where it is not null.
static RedNaviMTLRenderPipelineState *rn_pipeline(id<MTLDevice> dev, id desc, NSUInteger options, MTLRenderPipelineReflection *__strong *reflection, NSError **error) {
    if (error) *error = nil;
    if (reflection) *reflection = nil;
    if (rn_preloaded_libraries_unsupported(desc, error)) return nil;
    __block RedNaviMTLRenderPipelineState *s = nil;
    __block MTLRenderPipelineReflection *refl = nil;
    __block NSError *err = nil;
    rn_on_big_stack(^{
        RNRenderDescription *r = rn_describe(dev, desc, &err);
        if (!r) { rn_log("render pipeline %s: it cannot be described", [[desc label] UTF8String] ?: "-"); return; }
        if ((options & MTLPipelineOptionFailOnBinaryArchiveMiss) &&
            rn_archive_missed(options, [desc respondsToSelector:@selector(binaryArchives)] ? [desc valueForKey:@"binaryArchives"] : nil, ^{ return rn_render_key(&r->d); }, &err)) return;
        rn_rt_render_pipeline *p = rn_rt_render_pipeline_new(rn_rt(), &r->d);
        if (!p) {
            err = rn_rt_nserror(MTLLibraryErrorDomain, MTLLibraryErrorUnsupported,
                                [NSString stringWithFormat:@"render pipeline %s/%s", r->d.mesh.name ?: r->d.vertex.name, r->d.fragment.name ?: "-"]);
            rn_log("%s", err.localizedDescription.UTF8String);
            return;
        }
        s = [RedNaviMTLRenderPipelineState new];
        s->p = p; s->description_ = r; s->dev = dev; s->label = [[desc label] copy];
        if (reflection) refl = s.reflection;
    });
    if (error && !s) *error = err;
    if (reflection && s) *reflection = refl;
    return s;
}

@implementation RedNaviMTLDepthStencilState {
@public
    id<MTLDevice> dev;
    NSString *label;
    BOOL depthReads, depthWrites, stencilReads, stencilWrites;
}
- (void)dealloc { rn_rt_depth_stencil_free(s); }
// Private: AppleMetalOpenGLRenderer asks what a state does to the depth and stencil attachments.
- (BOOL)readsDepth { return depthReads; }
- (BOOL)writesDepth { return depthWrites; }
- (BOOL)readsStencil { return stencilReads; }
- (BOOL)writesStencil { return stencilWrites; }
- (id<MTLDevice>)device { return dev; }
- (NSString *)label { return label; }
- (MTLResourceID)gpuResourceID { return (MTLResourceID){0}; }
@end

static rn_rt_stencil rn_stencil(MTLStencilDescriptor *s) {
    if (!s) return (rn_rt_stencil){MTLCompareFunctionAlways, 0, 0, 0, 0xffffffffu, 0xffffffffu};
    return (rn_rt_stencil){rn_u32(s.stencilCompareFunction), rn_u32(s.stencilFailureOperation), rn_u32(s.depthFailureOperation), rn_u32(s.depthStencilPassOperation), s.readMask, s.writeMask};
}
static id rn_depth_stencil(id<MTLDevice> dev, MTLDepthStencilDescriptor *x) {
    if (!x) return nil;
    const rn_rt_depth_stencil_desc d = {rn_u32(x.depthCompareFunction), x.depthWriteEnabled, rn_stencil(x.frontFaceStencil), rn_stencil(x.backFaceStencil)};
    RedNaviMTLDepthStencilState *state = [RedNaviMTLDepthStencilState new];
    state->s = rn_rt_depth_stencil_new(rn_rt(), &d);
    state->dev = dev; state->label = [x.label copy];
    state->depthReads = x.depthCompareFunction != MTLCompareFunctionAlways && x.depthCompareFunction != MTLCompareFunctionNever;
    state->depthWrites = x.depthWriteEnabled;
    for (MTLStencilDescriptor *f in @[x.frontFaceStencil ?: [MTLStencilDescriptor new], x.backFaceStencil ?: [MTLStencilDescriptor new]]) {
        if (f.stencilCompareFunction != MTLCompareFunctionAlways && f.stencilCompareFunction != MTLCompareFunctionNever) state->stencilReads = YES;
        if (f.writeMask && (f.stencilFailureOperation || f.depthFailureOperation || f.depthStencilPassOperation)) state->stencilWrites = YES;
    }
    if (state->s) return state;
    rn_log("depth stencil state: %s", rn_rt_error());
    return nil;
}

void rn_render_install(Class k, Class sup) {
    typedef void (^made)(id<MTLRenderPipelineState>, NSError *);
    typedef void (^reflected)(id<MTLRenderPipelineState>, MTLRenderPipelineReflection *, NSError *);
    static void (^later)(id, id, NSUInteger, reflected) = ^(id self, id desc, NSUInteger options, reflected then) {
        desc = [desc copy];
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
            NSError *e = nil;
            MTLRenderPipelineReflection *r = nil;
            id p = rn_pipeline(self, desc, options, options & ~(NSUInteger)MTLPipelineOptionFailOnBinaryArchiveMiss ? &r : NULL, &e);
            then(p, r, e);
        });
    };
    static id (^now)(id, id, NSUInteger, void **, NSError **) = ^id(id self, id desc, NSUInteger options, void **reflection, NSError **error) {
        MTLRenderPipelineReflection *r = nil;
        id p = rn_pipeline(self, desc, options, reflection ? &r : NULL, error);
        if (reflection) *reflection = r ? (__bridge void *)(__bridge id)CFAutorelease(CFBridgingRetain(r)) : NULL;      // the caller does not own it
        return p;
    };
    rn_make(k, sup, "newRenderPipelineStateWithDescriptor:error:", "@32@0:8@16^@24", ^uintptr_t(id self, id d, NSError **e) { return GIVE(now(self, d, 0, NULL, e)); });
    rn_make(k, sup, "newRenderPipelineStateWithDescriptor:options:reflection:error:", "@48@0:8@16Q24^@32^@40", ^uintptr_t(id self, id d, NSUInteger o, void **r, NSError **e) {
        return GIVE(now(self, d, o, r, e));
    });
    rn_make(k, sup, "newRenderPipelineStateWithDescriptor:completionHandler:", "v32@0:8@16@?24", ^(id self, id d, made h) {
        later(self, d, 0, ^(id p, MTLRenderPipelineReflection *r, NSError *e) { h(p, e); });
    });
    rn_make(k, sup, "newRenderPipelineStateWithDescriptor:options:completionHandler:", "v40@0:8@16Q24@?32", ^(id self, id d, NSUInteger o, reflected h) { later(self, d, o, h); });
    rn_make(k, sup, "newRenderPipelineStateWithMeshDescriptor:options:reflection:error:", "@48@0:8@16Q24^@32^@40", ^uintptr_t(id self, id d, NSUInteger o, void **r, NSError **e) {
        return GIVE(now(self, d, o, r, e));
    });
    rn_make(k, sup, "newRenderPipelineStateWithMeshDescriptor:options:completionHandler:", "v40@0:8@16Q24@?32", ^(id self, id d, NSUInteger o, reflected h) { later(self, d, o, h); });
    rn_make(k, sup, "newDepthStencilStateWithDescriptor:", "@24@0:8@16", ^uintptr_t(id self, id d) { return GIVE(rn_depth_stencil(self, d)); });

    // Sample positions, and vertex amplification, which the runtime has not.
    rn_make(k, sup, "areProgrammableSamplePositionsSupported", "B16@0:8", ^BOOL(id self) { return rn_rt_programmable_sample_positions(rn_rt()); });
    rn_make(k, sup, "isProgrammableSamplePositionsSupported", "B16@0:8", ^BOOL(id self) { return rn_rt_programmable_sample_positions(rn_rt()); });
    rn_make(k, sup, "supportsVertexAmplificationCount:", "B24@0:8Q16", ^BOOL(id self, NSUInteger n) { return n == 1; });
    rn_make(k, sup, "getDefaultSamplePositions:count:", "v32@0:8^{?=ff}16Q24", ^(id self, MTLSamplePosition *out, NSUInteger n) {
        float p[64][2];
        if (n > 64 || !rn_rt_default_sample_positions(rn_rt(), (uint32_t)n, p)) { rn_refused("getDefaultSamplePositions"); return; }
        for (NSUInteger i = 0; i < n; i++) out[i] = (MTLSamplePosition){p[i][0], p[i][1]};
    });
}
