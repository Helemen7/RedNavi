// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Helemen7

// Pipeline reflection on Metal's public API, from the runtime's JSON (rn_m2rt.h): MTLBinding and the older MTLArgument answered by one object, and the struct types they name.
#import "rt.h"

#define U(key) [d[@key] unsignedIntegerValue]

static id rn_struct(NSArray *members);
static id rn_array(NSDictionary *d);
static id rn_pointer(NSDictionary *d);
static id rn_texture_reference(NSDictionary *d);

@interface RNTextureReference : MTLTextureReferenceType { @public NSDictionary *d; }
@end
@implementation RNTextureReference
- (MTLDataType)dataType { return MTLDataTypeTexture; }
- (MTLDataType)textureDataType { return (MTLDataType)U("type"); }
- (MTLTextureType)textureType { return (MTLTextureType)U("textureType"); }
- (MTLBindingAccess)access { return (MTLBindingAccess)U("access"); }
- (BOOL)isDepthTexture { return [d[@"depth"] boolValue]; }
@end

@interface RNPointer : MTLPointerType { @public NSDictionary *d; }
@end
@implementation RNPointer
- (MTLDataType)dataType { return MTLDataTypePointer; }
- (MTLDataType)elementType { return (MTLDataType)U("type"); }
- (MTLBindingAccess)access { return (MTLBindingAccess)U("access"); }
- (NSUInteger)alignment { return U("alignment"); }
- (NSUInteger)dataSize { return U("size"); }
- (BOOL)elementIsArgumentBuffer { return [d[@"argumentBuffer"] boolValue]; }
- (MTLStructType *)elementStructType { return rn_struct(d[@"struct"]); }
- (MTLArrayType *)elementArrayType { return rn_array(d[@"array"]); }
@end

@interface RNArray : MTLArrayType { @public NSDictionary *d; }
@end
@implementation RNArray
- (MTLDataType)dataType { return MTLDataTypeArray; }
- (MTLDataType)elementType { return (MTLDataType)U("type"); }
- (NSUInteger)arrayLength { return U("length"); }
- (NSUInteger)stride { return U("stride"); }
- (NSUInteger)argumentIndexStride { return U("indexStride"); }
- (MTLStructType *)elementStructType { return rn_struct(d[@"struct"]); }
- (MTLArrayType *)elementArrayType { return rn_array(d[@"array"]); }
- (MTLPointerType *)elementPointerType { return rn_pointer(d[@"pointer"]); }
- (MTLTextureReferenceType *)elementTextureReferenceType { return rn_texture_reference(d[@"texture"]); }
@end

@interface RNMember : MTLStructMember { @public NSDictionary *d; }
@end
@implementation RNMember
- (NSString *)name { return d[@"name"]; }
- (NSUInteger)offset { return U("offset"); }
- (MTLDataType)dataType { return (MTLDataType)U("type"); }
- (NSUInteger)argumentIndex { return U("index"); }
- (MTLStructType *)structType { return rn_struct(d[@"struct"]); }
- (MTLArrayType *)arrayType { return rn_array(d[@"array"]); }
- (MTLPointerType *)pointerType { return rn_pointer(d[@"pointer"]); }
- (MTLTextureReferenceType *)textureReferenceType { return rn_texture_reference(d[@"texture"]); }
@end

@interface RNStruct : MTLStructType { @public NSArray<MTLStructMember *> *list; }
@end
@implementation RNStruct
- (MTLDataType)dataType { return MTLDataTypeStruct; }
- (NSArray<MTLStructMember *> *)members { return list; }
- (MTLStructMember *)memberByName:(NSString *)name {
    for (MTLStructMember *m in list) if ([m.name isEqual:name]) return m;
    return nil;
}
@end

static id rn_struct(NSArray *members) {
    if (!members) return nil;
    NSMutableArray *list = [NSMutableArray arrayWithCapacity:members.count];
    for (NSDictionary *d in members) {
        RNMember *m = [RNMember new];
        m->d = d;
        [list addObject:m];
    }
    RNStruct *s = [RNStruct new];
    s->list = list;
    return s;
}
#define TYPE(function, class) static id function(NSDictionary *d) { if (!d) return nil; class *t = [class new]; t->d = d; return t; }
TYPE(rn_array, RNArray)
TYPE(rn_pointer, RNPointer)
TYPE(rn_texture_reference, RNTextureReference)

// One binding: MTLBinding's buffer, threadgroup memory and texture kinds, and MTLArgument. MTLArgumentType's values are MTLBindingType's.
@interface RNBinding : NSObject <MTLBufferBinding, MTLTextureBinding, MTLThreadgroupBinding> { @public NSDictionary *d; }
@end
@implementation RNBinding
- (NSString *)name { return d[@"name"]; }
- (MTLBindingType)type { return (MTLBindingType)U("binding"); }
- (MTLBindingAccess)access { return (MTLBindingAccess)U("access"); }
- (NSUInteger)index { return U("index"); }
- (BOOL)isUsed { return [d[@"used"] boolValue]; }
- (BOOL)isActive { return [d[@"used"] boolValue]; }
- (BOOL)isArgument { return [d[@"argument"] boolValue]; }
- (NSUInteger)bufferAlignment { return U("alignment"); }
- (NSUInteger)bufferDataSize { return U("size"); }
- (MTLDataType)bufferDataType { return self.type == MTLBindingTypeBuffer ? (MTLDataType)U("type") : MTLDataTypeNone; }
- (MTLStructType *)bufferStructType { return rn_struct(d[@"struct"]); }
- (MTLPointerType *)bufferPointerType { return rn_pointer(d[@"pointer"]); }
- (MTLTextureType)textureType { return (MTLTextureType)U("textureType"); }
- (MTLDataType)textureDataType { return self.type == MTLBindingTypeTexture ? (MTLDataType)U("type") : MTLDataTypeNone; }
- (BOOL)isDepthTexture { return [d[@"depth"] boolValue]; }
- (NSUInteger)arrayLength { return self.type == MTLBindingTypeTexture ? MAX(U("length"), 1u) : 1; }
- (NSUInteger)threadgroupMemoryAlignment { return self.type == MTLBindingTypeThreadgroupMemory ? U("alignment") : 0; }
- (NSUInteger)threadgroupMemoryDataSize { return self.type == MTLBindingTypeThreadgroupMemory ? U("size") : 0; }
@end

static NSDictionary<NSString *, NSArray *> *rn_stages(char *json) {
    if (!json) { rn_refused("pipeline reflection"); return nil; }
    NSDictionary *parsed = [NSJSONSerialization JSONObjectWithData:[NSData dataWithBytesNoCopy:json length:strlen(json) freeWhenDone:NO] options:0 error:nil];
    rn_rt_string_free(json);
    NSMutableDictionary *out = [NSMutableDictionary dictionaryWithCapacity:4];
    for (NSString *stage in parsed) {
        NSMutableArray *list = [NSMutableArray array];
        for (NSDictionary *d in parsed[stage]) {
            RNBinding *b = [RNBinding new];
            b->d = d;
            [list addObject:b];
        }
        out[stage] = list;
    }
    return parsed ? out : nil;
}

@interface RNRenderReflection : MTLRenderPipelineReflection { @public NSDictionary<NSString *, NSArray *> *stages; }
@end
@implementation RNRenderReflection
- (NSArray *)vertexBindings { return stages[@"vertex"] ?: @[]; }
- (NSArray *)fragmentBindings { return stages[@"fragment"] ?: @[]; }
- (NSArray *)objectBindings { return stages[@"object"] ?: @[]; }
- (NSArray *)meshBindings { return stages[@"mesh"] ?: @[]; }
- (NSArray *)tileBindings { return @[]; }
- (NSArray *)vertexArguments { return (id)self.vertexBindings; }
- (NSArray *)fragmentArguments { return (id)self.fragmentBindings; }
- (NSArray *)tileArguments { return @[]; }
@end
@interface RNComputeReflection : MTLComputePipelineReflection { @public NSDictionary<NSString *, NSArray *> *stages; }
@end
@implementation RNComputeReflection
- (NSArray *)bindings { return stages[@"kernel"] ?: @[]; }
- (NSArray *)arguments { return (id)self.bindings; }
@end

RNWrites rn_texture_writes(NSArray *bindings) {
    RNWrites out = {{0, 0}};
    if (!bindings) return (RNWrites){{~0ull, ~0ull}};
    for (RNBinding *b in bindings) {
        if (b.type != MTLBindingTypeTexture || b.access == MTLBindingAccessReadOnly) continue;
        for (NSUInteger i = b.index; i < b.index + b.arrayLength && i < 128; i++) out.w[i / 64] |= 1ull << (i % 64);
    }
    return out;
}

MTLRenderPipelineReflection *rn_render_reflection(char *json) {
    NSDictionary *stages = rn_stages(json);
    if (!stages) return nil;
    RNRenderReflection *r = [RNRenderReflection new];
    r->stages = stages;
    return r;
}
MTLComputePipelineReflection *rn_compute_reflection(char *json) {
    NSDictionary *stages = rn_stages(json);
    if (!stages) return nil;
    RNComputeReflection *r = [RNComputeReflection new];
    r->stages = stages;
    return r;
}
