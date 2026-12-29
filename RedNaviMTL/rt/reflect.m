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

@interface RNStruct : MTLStructType { @public NSArray<MTLStructMember *> *list; NSString *called; }
@end
@implementation RNStruct
- (MTLDataType)dataType { return MTLDataTypeStruct; }
- (NSString *)typeName { return called; }          // private, of a stitchable function's types only: Core Image knows its samplers by it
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
@interface RNBinding : NSObject <MTLBufferBinding, MTLTextureBinding, MTLThreadgroupBinding> { @public NSDictionary *d; RedNaviMTLFunction *function; }
@end
@implementation RNBinding
// A buffer of the vertex descriptor is no argument of the function: it keeps the runtime's name.
- (NSString *)name { return function && function->gl && ![d[@"name"] hasPrefix:@"vertexBuffer."] ? rn_gl_name(function.functionType, self.type, self.index) : d[@"name"]; }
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

static NSDictionary<NSString *, NSArray *> *rn_stages(char *json, NSDictionary<NSString *, RedNaviMTLFunction *> *functions) {
    if (!json) { rn_refused("pipeline reflection"); return nil; }
    NSDictionary *parsed = [NSJSONSerialization JSONObjectWithData:[NSData dataWithBytesNoCopy:json length:strlen(json) freeWhenDone:NO] options:0 error:nil];
    rn_rt_string_free(json);
    NSMutableDictionary *out = [NSMutableDictionary dictionaryWithCapacity:4];
    for (NSString *stage in parsed) {
        NSMutableArray *list = [NSMutableArray array];
        for (NSDictionary *d in parsed[stage]) {
            RNBinding *b = [RNBinding new];
            b->d = d; b->function = functions[stage];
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

MTLRenderPipelineReflection *rn_render_reflection(char *json, NSDictionary<NSString *, RedNaviMTLFunction *> *functions) {
    NSDictionary *stages = rn_stages(json, functions);
    if (!stages) return nil;
    RNRenderReflection *r = [RNRenderReflection new];
    r->stages = stages;
    return r;
}
MTLComputePipelineReflection *rn_compute_reflection(char *json, RedNaviMTLFunction *function) {
    NSDictionary *stages = rn_stages(json, @{@"kernel": function});
    if (!stages) return nil;
    RNComputeReflection *r = [RNComputeReflection new];
    r->stages = stages;
    return r;
}

id rn_buffer_binding(RedNaviMTLFunction *f, NSUInteger index) {
    NSMutableArray *held = [NSMutableArray new];
    const rn_rt_function described = rn_describe_function(f, held);
    NSDictionary<NSString *, NSArray *> *stages = rn_stages(rn_function_json(&described), @{@"kernel": f, @"function": f});
    for (NSString *stage in stages)
        for (RNBinding *b in stages[stage]) if (b.type == MTLBindingTypeBuffer && b.index == index) return b;
    return nil;
}
RedNaviMTLFunction *rn_binding_function(id binding) {
    RNBinding *b = [binding isKindOfClass:[RNBinding class]] ? binding : nil;
    return b && b.type == MTLBindingTypeBuffer ? b->function : nil;
}

// ---- the result and arguments of a [[stitchable]] function (private; Core Image makes its kernels of them), from the air.stitching_info node of its AIR (rn_rt_function_stitching).
// Apple's own functions ask the vendor's backend compiler for them. The numbers are what an Intel driver reports for Core Image's own libraries (tools/ci_kernel_test.m compares them).

@interface RNPlainType : MTLType { @public MTLDataType type; }
@end
@implementation RNPlainType
- (MTLDataType)dataType { return type; }
@end

@interface RNParameter : RNBinding { @public MTLType *is; }
@end
@implementation RNParameter
- (MTLType *)dataTypeDescription { return self.type == MTLBindingTypeSampler ? nil : is; }
@end

static id rn_at(NSArray *node, NSUInteger i, Class c) { return i < node.count && [node[i] isKindOfClass:c] ? node[i] : nil; }
#define TEXT(node, i) ((NSString *)rn_at(node, i, NSString.class))
#define NODE(node, i) ((NSArray *)rn_at(node, i, NSArray.class))
#define NUMBER(node, i) [(NSNumber *)rn_at(node, i, NSNumber.class) unsignedIntegerValue]

// A type node (kind, size, alignment, address space, then what the kind needs) as reflection states types: "type", with "struct" and "structName", "pointer" or "texture". nil if not known.
static NSDictionary *rn_air_type(NSArray *n) {
    static NSDictionary<NSString *, NSNumber *> *plain, *shapes;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        plain = @{@"air.float_type": @(MTLDataTypeFloat), @"air.half_type": @(MTLDataTypeHalf), @"air.int_type": @(MTLDataTypeInt), @"air.uint_type": @(MTLDataTypeUInt),
                  @"air.short_type": @(MTLDataTypeShort), @"air.ushort_type": @(MTLDataTypeUShort), @"air.char_type": @(MTLDataTypeChar), @"air.uchar_type": @(MTLDataTypeUChar),
                  @"air.bool_type": @(MTLDataTypeBool), @"air.long_type": @(MTLDataTypeLong), @"air.ulong_type": @(MTLDataTypeULong), @"air.sampler_type": @(MTLDataTypeSampler)};
        shapes = @{@"1d_type": @(MTLTextureType1D), @"1d_array_type": @(MTLTextureType1DArray), @"2d_type": @(MTLTextureType2D), @"2d_array_type": @(MTLTextureType2DArray),
                   @"2d_ms_type": @(MTLTextureType2DMultisample), @"cube_type": @(MTLTextureTypeCube), @"cube_array_type": @(MTLTextureTypeCubeArray), @"3d_type": @(MTLTextureType3D)};
    });
    NSString *kind = TEXT(n, 0);
    if (!kind) return nil;
    NSNumber *size = @(NUMBER(n, 1)), *alignment = @(NUMBER(n, 2));
    if (plain[kind]) return @{@"type": plain[kind], @"size": size, @"alignment": alignment};
    if ([kind isEqual:@"air.struct_type"]) {                   // ..., name, node of air.record_field (offset, alignment, type, name)
        NSMutableArray *members = [NSMutableArray array];
        for (NSArray *field in NODE(n, 5)) {
            NSMutableDictionary *m = [field isKindOfClass:NSArray.class] ? [rn_air_type(NODE(field, 3)) mutableCopy] : nil;
            if (!m) return nil;
            m[@"name"] = TEXT(field, 4) ?: @"";
            m[@"offset"] = @(NUMBER(field, 1));
            [members addObject:m];
        }
        return @{@"type": @(MTLDataTypeStruct), @"struct": members, @"structName": TEXT(n, 4) ?: @"", @"size": size, @"alignment": alignment};
    }
    NSDictionary *of = rn_air_type(NODE(n, 4));                // the element type of all the others
    const NSUInteger element = [of[@"type"] unsignedIntegerValue], columns = NUMBER(n, 5), rows = NUMBER(n, 6);
    if (!of) return nil;
    if ([kind isEqual:@"air.vector_type"])                     // the vectors follow their scalar: Float, Float2, Float3, Float4
        return columns >= 2 && columns <= 4 ? @{@"type": @(element + columns - 1), @"size": size, @"alignment": alignment} : nil;
    if ([kind isEqual:@"air.matrix_type"]) {                   // Float2x2, 2x3, 2x4, 3x2, ...
        if (columns < 2 || columns > 4 || rows < 2 || rows > 4 || (element != MTLDataTypeFloat && element != MTLDataTypeHalf)) return nil;
        return @{@"type": @((element == MTLDataTypeFloat ? MTLDataTypeFloat2x2 : MTLDataTypeHalf2x2) + (columns - 2) * 3 + rows - 2), @"size": size, @"alignment": alignment};
    }
    if ([kind isEqual:@"air.lvalue_reference_type"] || [kind isEqual:@"air.pointer_type"]) {
        NSMutableDictionary *to = [of mutableCopy];
        to[@"access"] = @(MTLBindingAccessReadOnly);
        return @{@"type": @(MTLDataTypePointer), @"pointer": to};
    }
    const BOOL depth = [kind hasPrefix:@"air.depth_"];
    if (!depth && ![kind hasPrefix:@"air.texture_"]) return nil;
    NSNumber *shape = shapes[[kind substringFromIndex:depth ? 10 : 12]];
    NSString *access = TEXT(n, 5);
    const MTLBindingAccess how = [access isEqual:@"write"] ? MTLBindingAccessWriteOnly : [access isEqual:@"read_write"] ? MTLBindingAccessReadWrite : MTLBindingAccessReadOnly;
    return shape ? @{@"type": @(MTLDataTypeTexture), @"texture": @{@"type": @(element), @"textureType": shape, @"depth": @(depth), @"access": @(how)}} : nil;
}

static id rn_type(NSDictionary *d) {
    id t = rn_pointer(d[@"pointer"]) ?: rn_texture_reference(d[@"texture"]) ?: rn_struct(d[@"struct"]);
    if (d[@"struct"]) ((RNStruct *)t)->called = d[@"structName"];
    if (t) return t;
    RNPlainType *p = [RNPlainType new];
    p->type = (MTLDataType)U("type");
    return p;
}

BOOL rn_stitching_signature(const rn_rt_library *l, uint32_t i, id __strong *result, NSArray *__strong *arguments) {
    char *json = rn_rt_function_stitching(l, i);
    if (!json) { rn_refused("stitchable function's signature"); return NO; }
    NSArray *info = [NSJSONSerialization JSONObjectWithData:[NSData dataWithBytesNoCopy:json length:strlen(json) freeWhenDone:NO] options:0 error:nil];
    rn_rt_string_free(json);
    if (![info isKindOfClass:NSArray.class] || info.count < 2) return NO;
    // The result (null: void, 61, which has no name in the headers), then an air.stitching_argument for each parameter: its air.stitching_type and its name, if it has one.
    NSArray *type = NODE(info, 1);
    NSDictionary *returned = type ? rn_air_type(NODE(type, 1)) : @{@"type": @61};
    NSMutableArray *list = [NSMutableArray array];
    for (NSUInteger k = 2; returned && k < info.count; k++) {
        NSArray *a = NODE(info, k);
        NSDictionary *t = rn_air_type(NODE(NODE(a, 1), 1));
        if (!t) { rn_log("stitchable function: the type of argument %lu is not known", (unsigned long)k - 2); return NO; }
        const NSUInteger what = [t[@"type"] unsignedIntegerValue];
        // 18 a value, 28 a pointer or reference, 29 a struct: private values of MTLArgumentType, as measured
        const NSUInteger binding = what == MTLDataTypeTexture ? MTLBindingTypeTexture : what == MTLDataTypeSampler ? MTLBindingTypeSampler : what == MTLDataTypePointer ? 28 : what == MTLDataTypeStruct ? 29 : 18;
        NSMutableDictionary *d = [NSMutableDictionary dictionaryWithDictionary:t[@"texture"] ?: @{}];
        d[@"name"] = TEXT(a, 2) ?: @"";
        d[@"binding"] = @(binding);
        RNParameter *p = [RNParameter new];
        p->d = d; p->is = rn_type(t);
        [list addObject:p];
    }
    if (!returned) { rn_log("stitchable function: the type of its result is not known"); return NO; }
    *result = rn_type(returned);
    *arguments = list;
    return YES;
}
