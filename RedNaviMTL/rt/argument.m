// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Helemen7

// MTLArgumentEncoder. Upstream states where each argument of an argument buffer goes (rn_rt_argument_layout, and the same for argument descriptors); the encoder writes there what
// the shader reads: a buffer's address, a resource ID of 8 bytes for a texture, a sampler or another object, and constants as they are. Metal's own encoder does not work over this
// device: -[MTLIOAccelDevice newIndirectArgumentEncoderWithLayout:] aborts, and a function asserts that there is no argument buffer at the index.

#import "rt.h"

enum { ARG_BUFFER = 0, ARG_TEXTURE, ARG_SAMPLER, ARG_CONSTANT, ARG_OBJECT, ARG_STRUCT };      // rn_m2rt.h

@interface RedNaviMTLArgumentEncoder : NSObject <MTLArgumentEncoder> {
@public
    id<MTLDevice> dev;
    NSDictionary *layout;
    id<MTLBuffer> target;
    NSUInteger base;
}
@end

static RedNaviMTLArgumentEncoder *rn_encoder(id<MTLDevice> d, NSDictionary *layout) {
    RedNaviMTLArgumentEncoder *e = [RedNaviMTLArgumentEncoder new];
    e->dev = d;
    e->layout = layout;
    return e;
}
// Takes the runtime's string over.
static NSDictionary *rn_layout(char *json, const char *what) {
    if (!json) { rn_refused(what); return nil; }
    NSData *data = [NSData dataWithBytesNoCopy:json length:strlen(json) freeWhenDone:NO];
    NSDictionary *d = [NSJSONSerialization JSONObjectWithData:data options:0 error:NULL];
    rn_rt_string_free(json);
    return d;
}
// The member that holds argument `index`, at the element it names: its offset from the layout's start in *offset.
static NSDictionary *rn_member(NSDictionary *layout, NSUInteger index, NSUInteger *offset) {
    for (NSDictionary *m in layout[@"members"]) {
        const NSUInteger first = [m[@"id"] unsignedIntegerValue], count = [m[@"count"] unsignedIntegerValue], span = [m[@"span"] unsignedIntegerValue];
        if (index < first || !span || index - first >= count * span) continue;
        *offset += [m[@"offset"] unsignedIntegerValue] + (index - first) / span * [m[@"stride"] unsignedIntegerValue];
        if ([m[@"type"] intValue] == ARG_STRUCT) return rn_member(m[@"layout"], (index - first) % span, offset);
        return m;
    }
    return nil;
}

@implementation RedNaviMTLArgumentEncoder
@synthesize label;
- (id<MTLDevice>)device { return dev; }
- (NSUInteger)encodedLength { return [layout[@"length"] unsignedIntegerValue]; }
- (NSUInteger)alignment { return [layout[@"alignment"] unsignedIntegerValue]; }
- (void)setArgumentBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset { target = buffer; base = offset; }
- (void)setArgumentBuffer:(id<MTLBuffer>)buffer startOffset:(NSUInteger)start arrayElement:(NSUInteger)element { [self setArgumentBuffer:buffer offset:start + element * self.encodedLength]; }

// Where argument `index` of the wanted kind lies in the argument buffer, or NULL.
- (uint8_t *)at:(NSUInteger)index kind:(int)kind bytes:(NSUInteger)bytes {
    NSUInteger offset = 0;
    NSDictionary *m = rn_member(layout, index, &offset);
    uint8_t *p = target.contents;
    if (!m || [m[@"type"] intValue] != kind || !p || base + offset + bytes > target.length) {
        rn_log("argument encoder: nothing of kind %d to write at index %lu", kind, (unsigned long)index);
        return NULL;
    }
    return p + base + offset;
}
- (void)put:(uint64_t)value kind:(int)kind at:(NSUInteger)index {
    uint8_t *p = [self at:index kind:kind bytes:sizeof value];
    if (p) memcpy(p, &value, sizeof value);
}
- (void)setBuffer:(id<MTLBuffer>)b offset:(NSUInteger)offset atIndex:(NSUInteger)index { [self put:b ? b.gpuAddress + offset : 0 kind:ARG_BUFFER at:index]; }
- (void)setTexture:(id<MTLTexture>)t atIndex:(NSUInteger)index { [self put:t ? t.gpuResourceID._impl : 0 kind:ARG_TEXTURE at:index]; }
- (void)setSamplerState:(id<MTLSamplerState>)s atIndex:(NSUInteger)index { [self put:s ? s.gpuResourceID._impl : 0 kind:ARG_SAMPLER at:index]; }
- (void)object:(id)o at:(NSUInteger)index { [self put:o ? [(id<MTLTexture>)o gpuResourceID]._impl : 0 kind:ARG_OBJECT at:index]; }      // every such object answers gpuResourceID
- (void)setRenderPipelineState:(id<MTLRenderPipelineState>)o atIndex:(NSUInteger)i { [self object:o at:i]; }
- (void)setComputePipelineState:(id<MTLComputePipelineState>)o atIndex:(NSUInteger)i { [self object:o at:i]; }
- (void)setIndirectCommandBuffer:(id<MTLIndirectCommandBuffer>)o atIndex:(NSUInteger)i { [self object:o at:i]; }
- (void)setDepthStencilState:(id<MTLDepthStencilState>)o atIndex:(NSUInteger)i { [self object:o at:i]; }
- (void)setAccelerationStructure:(id<MTLAccelerationStructure>)o atIndex:(NSUInteger)i { [self object:o at:i]; }
- (void)setVisibleFunctionTable:(id<MTLVisibleFunctionTable>)o atIndex:(NSUInteger)i { [self object:o at:i]; }
- (void)setIntersectionFunctionTable:(id<MTLIntersectionFunctionTable>)o atIndex:(NSUInteger)i { [self object:o at:i]; }
- (void *)constantDataAtIndex:(NSUInteger)index { return [self at:index kind:ARG_CONSTANT bytes:1]; }

#define RANGE(one, ...) do { for (NSUInteger i = 0; i < range.length; i++) [self one:__VA_ARGS__ atIndex:range.location + i]; } while (0)
- (void)setBuffers:(const id<MTLBuffer> __unsafe_unretained [])b offsets:(const NSUInteger [])offsets withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; i++) [self setBuffer:b[i] offset:offsets[i] atIndex:range.location + i];
}
- (void)setTextures:(const id<MTLTexture> __unsafe_unretained [])t withRange:(NSRange)range { RANGE(setTexture, t[i]); }
- (void)setSamplerStates:(const id<MTLSamplerState> __unsafe_unretained [])s withRange:(NSRange)range { RANGE(setSamplerState, s[i]); }
- (void)setRenderPipelineStates:(const id<MTLRenderPipelineState> __unsafe_unretained [])o withRange:(NSRange)range { RANGE(setRenderPipelineState, o[i]); }
- (void)setComputePipelineStates:(const id<MTLComputePipelineState> __unsafe_unretained [])o withRange:(NSRange)range { RANGE(setComputePipelineState, o[i]); }
- (void)setIndirectCommandBuffers:(const id<MTLIndirectCommandBuffer> __unsafe_unretained [])o withRange:(NSRange)range { RANGE(setIndirectCommandBuffer, o[i]); }
- (void)setVisibleFunctionTables:(const id<MTLVisibleFunctionTable> __unsafe_unretained [])o withRange:(NSRange)range { RANGE(setVisibleFunctionTable, o[i]); }
- (void)setIntersectionFunctionTables:(const id<MTLIntersectionFunctionTable> __unsafe_unretained [])o withRange:(NSRange)range { RANGE(setIntersectionFunctionTable, o[i]); }

- (id<MTLArgumentEncoder>)newArgumentEncoderForBufferAtIndex:(NSUInteger)index {
    NSUInteger offset = 0;
    NSDictionary *inner = rn_member(layout, index, &offset)[@"layout"];
    return inner ? rn_encoder(dev, inner) : nil;
}
@end

// The reflection, where it is asked for, is the function's binding at the index.
static id<MTLArgumentEncoder> rn_function_encoder(id<MTLFunction> fn, id<MTLDevice> d, NSUInteger index, MTLAutoreleasedArgument *reflection) {
    if (reflection) *reflection = nil;
    RedNaviMTLFunction *f = rn_own_function(fn, d);
    if (!f) { rn_log("newArgumentEncoderWithBufferIndex: no AIR for function %s", fn.name.UTF8String); return nil; }
    NSMutableArray *held = [NSMutableArray new];
    const rn_rt_function r = rn_describe_function(f, held);
    NSDictionary *layout = rn_layout(rn_rt_argument_layout(r.library, r.name, r.constants, r.nconstants, rn_u32(index)), "newArgumentEncoderWithBufferIndex:");
    if (!layout) return nil;
    if (reflection) *reflection = rn_buffer_binding(f, index);
    return rn_encoder(d, layout);
}

@implementation RedNaviMTLFunction (ArgumentEncoder)
- (id<MTLArgumentEncoder>)newArgumentEncoderWithBufferIndex:(NSUInteger)index { return rn_function_encoder(self, self.device, index, NULL); }
- (id<MTLArgumentEncoder>)newArgumentEncoderWithBufferIndex:(NSUInteger)index reflection:(MTLAutoreleasedArgument *)reflection {
    return rn_function_encoder(self, self.device, index, reflection);
}
@end

// Functions of a library that Metal compiled from source are Metal's own objects: their class answers this method too, and is taken over for the functions of this device.
static void rn_take_function_class(Class functions, Class device) {
    for (int reflected = 0; reflected < 2; reflected++) {
        SEL s = sel_registerName(reflected ? "newArgumentEncoderWithBufferIndex:reflection:" : "newArgumentEncoderWithBufferIndex:");
        Method m = class_getInstanceMethod(functions, s);
        IMP was = m ? method_getImplementation(m) : NULL;
        // "new": the answer is handed over retained
        uintptr_t (^make)(id<MTLFunction>, NSUInteger, MTLAutoreleasedArgument *) = ^uintptr_t(id<MTLFunction> f, NSUInteger index, MTLAutoreleasedArgument *reflection) {
            return GIVE(rn_function_encoder(f, f.device, index, reflection));
        };
        IMP taken = reflected
            ? imp_implementationWithBlock(^uintptr_t(id<MTLFunction> f, NSUInteger index, MTLAutoreleasedArgument *reflection) {
                  if (was && ![(id)f.device isKindOfClass:device]) return ((uintptr_t (*)(id, SEL, NSUInteger, MTLAutoreleasedArgument *))was)(f, s, index, reflection);
                  return make(f, index, reflection);
              })
            : imp_implementationWithBlock(^uintptr_t(id<MTLFunction> f, NSUInteger index) {
                  if (was && ![(id)f.device isKindOfClass:device]) return ((uintptr_t (*)(id, SEL, NSUInteger))was)(f, s, index);
                  return make(f, index, NULL);
              });
        class_replaceMethod(functions, s, taken, reflected ? "@32@0:8Q16^@24" : "@24@0:8Q16");
    }
}

void rn_argument_install(Class k, Class sup) {
    Class metals = objc_getClass("_MTLFunctionInternal");
    if (metals) rn_take_function_class(metals, k);
    rn_make(k, sup, "newArgumentEncoderWithBufferBinding:", "@24@0:8@16", ^uintptr_t(id self, id<MTLBufferBinding> binding) {
        RedNaviMTLFunction *f = rn_binding_function(binding);
        if (!f) { rn_log("newArgumentEncoderWithBufferBinding: not a buffer binding of this device's reflection"); return 0; }
        return GIVE(rn_function_encoder(f, self, binding.index, NULL));
    });
    rn_make(k, sup, "newArgumentEncoderWithArguments:", "@24@0:8@16", ^uintptr_t(id self, NSArray<MTLArgumentDescriptor *> *arguments) {
        NSMutableData *list = [NSMutableData dataWithLength:arguments.count * sizeof(rn_rt_argument)];
        rn_rt_argument *a = list.mutableBytes;
        for (MTLArgumentDescriptor *d in arguments)
            *a++ = (rn_rt_argument){(uint32_t)d.dataType, rn_u32(d.index), rn_u32(d.arrayLength), rn_u32(d.constantBlockAlignment)};
        NSDictionary *layout = rn_layout(rn_rt_argument_layout_descriptors(list.bytes, rn_u32(arguments.count)), "newArgumentEncoderWithArguments:");
        return GIVE(layout ? rn_encoder(self, layout) : nil);
    });
}
