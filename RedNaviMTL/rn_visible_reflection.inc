// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Helemen7

// -returnType and -arguments of a visible function (private; Core Image reads them on every kernel it makes). Apple's _MTLFunctionInternal asks the vendor's backend compiler for them and
// this device has none, so both were nil: +[CIColorKernel kernelWithString:] then read a null pointer and Preview crashed on opening an image (found on an RX 7700 XT, 2026-12-23, and the
// same on the RX 7800 XT). The AIR of a stitchable function carries the answer in its air.stitching_info node: the type of the result (null for void), then one air.stitching_argument
// (type, name) per parameter. The numbers below are what an Intel driver reports for the functions of Core Image's own libraries (tools/ci_kernel_test.m compares them).
@interface RNType : NSObject { @public NSUInteger dt, elem, acc, align_, size_, tt; BOOL depth; NSArray *members_; NSString *tname; }
@end
@implementation RNType
+ (void)initialize { if (self == [RNType class]) rn_add_default_resolver(self); }
- (MTLDataType)dataType { return (MTLDataType)dt; }
- (NSArray *)members { return members_; }                       // a struct
- (NSString *)typeName { return tname; }                        // of a struct: Core Image knows its samplers by it ("coreimage::Sampler")
- (MTLDataType)elementType { return (MTLDataType)elem; }        // a pointer or a reference
- (NSUInteger)alignment { return align_; }
- (NSUInteger)dataSize { return size_; }
- (MTLBindingAccess)access { return (MTLBindingAccess)acc; }
- (MTLTextureType)textureType { return (MTLTextureType)tt; }    // a texture
- (MTLDataType)textureDataType { return (MTLDataType)elem; }
- (BOOL)isDepthTexture { return depth; }
@end
@interface RNStructMember : NSObject { @public NSString *name_; NSUInteger off; RNType *t; }
@end
@implementation RNStructMember
+ (void)initialize { if (self == [RNStructMember class]) rn_add_default_resolver(self); }
- (NSString *)name { return name_; }
- (NSUInteger)offset { return off; }
- (MTLDataType)dataType { return (MTLDataType)t->dt; }
- (id)structType { return t->dt == MTLDataTypeStruct ? t : nil; }
- (id)textureReferenceType { return t->dt == MTLDataTypeTexture ? t : nil; }
- (id)pointerType { return t->dt == MTLDataTypePointer ? t : nil; }
@end

enum { RN_MD_MAX = 64 };
static rn_llvm_md_api rn_md;                                   // of the LLVM next to RADV
static unsigned rn_md_node(void *v, void **ops) {                // the operands of a node, 0 for null, a string or a node that is too long
    const unsigned n = v ? rn_md.md_count(v) : 0;
    if (!n || n > RN_MD_MAX) return 0;
    rn_md.md_ops(v, ops);
    return n;
}
static NSString *rn_md_str(void *v) {
    unsigned n = 0;
    const char *s = v ? rn_md.md_string(v, &n) : NULL;
    return s ? [[NSString alloc] initWithBytes:s length:n encoding:NSUTF8StringEncoding] : nil;
}
static NSUInteger rn_md_int(void *v) { return v && rn_md.is_int(v) ? (NSUInteger)rn_md.int_value(v) : 0; }

// A type node: kind, size, alignment, address spaces, then what the kind needs. nil for a kind that is not known.
static RNType *rn_md_type(void *v, int depth) {
    void *o[RN_MD_MAX];
    const unsigned n = rn_md_node(v, o);
    NSString *k = n >= 3 ? rn_md_str(o[0]) : nil;
    if (!k || depth > 8) return nil;
    static NSDictionary<NSString *, NSNumber *> *scalars;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        scalars = @{@"air.float_type": @(MTLDataTypeFloat), @"air.half_type": @(MTLDataTypeHalf), @"air.int_type": @(MTLDataTypeInt), @"air.uint_type": @(MTLDataTypeUInt),
                    @"air.short_type": @(MTLDataTypeShort), @"air.ushort_type": @(MTLDataTypeUShort), @"air.char_type": @(MTLDataTypeChar), @"air.uchar_type": @(MTLDataTypeUChar),
                    @"air.bool_type": @(MTLDataTypeBool), @"air.long_type": @(MTLDataTypeLong), @"air.ulong_type": @(MTLDataTypeULong)};
    });
    RNType *t = [RNType new];
    t->size_ = rn_md_int(o[1]); t->align_ = rn_md_int(o[2]);
    if (scalars[k]) { t->dt = scalars[k].unsignedIntegerValue; return t; }
    if ([k isEqualToString:@"air.sampler_type"]) { t->dt = MTLDataTypeSampler; return t; }
    if ([k isEqualToString:@"air.struct_type"]) {                // ..., name, node of air.record_field (offset, alignment, type, name)
        void *f[RN_MD_MAX], *r[RN_MD_MAX];
        const unsigned nf = n >= 6 ? rn_md_node(o[5], f) : 0;
        NSMutableArray *a = [NSMutableArray array];
        for (unsigned i = 0; i < nf; i++) {
            RNStructMember *m = [RNStructMember new];
            if (rn_md_node(f[i], r) < 5 || !(m->t = rn_md_type(r[3], depth + 1))) return nil;
            m->off = rn_md_int(r[1]); m->name_ = rn_md_str(r[4]) ?: @"";
            [a addObject:m];
        }
        t->dt = MTLDataTypeStruct; t->members_ = a; t->tname = rn_md_str(o[4]);
        return t;
    }
    RNType *e = n >= 5 ? rn_md_type(o[4], depth + 1) : nil;      // the element type of all the others
    if (!e) return nil;
    if ([k isEqualToString:@"air.vector_type"]) {                // in MTLDataType the vectors follow their scalar: Float, Float2, Float3, Float4
        const NSUInteger c = n >= 6 ? rn_md_int(o[5]) : 0;
        if (c < 2 || c > 4) return nil;
        t->dt = e->dt + c - 1;
        return t;
    }
    if ([k isEqualToString:@"air.matrix_type"]) {                // columns, rows; Float2x2, 2x3, 2x4, 3x2, ...
        const NSUInteger c = n >= 7 ? rn_md_int(o[5]) : 0, r = n >= 7 ? rn_md_int(o[6]) : 0;
        if (c < 2 || c > 4 || r < 2 || r > 4 || (e->dt != MTLDataTypeFloat && e->dt != MTLDataTypeHalf)) return nil;
        t->dt = (e->dt == MTLDataTypeFloat ? MTLDataTypeFloat2x2 : MTLDataTypeHalf2x2) + (c - 2) * 3 + (r - 2);
        return t;
    }
    if ([k isEqualToString:@"air.lvalue_reference_type"] || [k isEqualToString:@"air.pointer_type"]) {
        t->dt = MTLDataTypePointer; t->elem = e->dt; t->size_ = e->size_; t->align_ = e->align_;
        return t;
    }
    if ([k hasPrefix:@"air.texture_"] || [k hasPrefix:@"air.depth_"]) {
        NSString *shape = [k substringFromIndex:[k hasPrefix:@"air.depth_"] ? 10 : 12], *access = n >= 6 ? rn_md_str(o[5]) : nil;
        NSDictionary *shapes = @{@"1d_type": @(MTLTextureType1D), @"1d_array_type": @(MTLTextureType1DArray), @"2d_type": @(MTLTextureType2D), @"2d_array_type": @(MTLTextureType2DArray),
                                 @"2d_ms_type": @(MTLTextureType2DMultisample), @"cube_type": @(MTLTextureTypeCube), @"cube_array_type": @(MTLTextureTypeCubeArray), @"3d_type": @(MTLTextureType3D)};
        if (!shapes[shape]) return nil;
        t->dt = MTLDataTypeTexture; t->elem = e->dt; t->tt = [shapes[shape] unsignedIntegerValue]; t->depth = [k hasPrefix:@"air.depth_"];
        t->acc = [access isEqualToString:@"write"] ? MTLBindingAccessWriteOnly : [access isEqualToString:@"read_write"] ? MTLBindingAccessReadWrite : MTLBindingAccessReadOnly;
        return t;
    }
    return nil;
}

// @[result type, @[RNArgument ...]], or nil when the function has no stitching information or a type this does not know (the callers then get nil, as before).
static NSArray *rn_visible_signature(NSData *bitcode) {
    static void *(*ctx_create)(void);
    static void (*ctx_dispose)(void *), (*mod_dispose)(void *), (*membuf_dispose)(void *);
    static void *(*membuf)(const char *, size_t, const char *);
    static int (*parse)(void *, void *, void **);
    static BOOL ready;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        char path[1024];
        snprintf(path, sizeof(path), "%s/libLLVM.dylib", rn_vk_dir());
        void *ll = dlopen(path, RTLD_NOW | RTLD_LOCAL);          // RADV and the translator have it loaded already
        if (!ll) { rn_log("visible functions have no reflection: %s", dlerror()); return; }
        ctx_create = dlsym(ll, "LLVMContextCreate"); ctx_dispose = dlsym(ll, "LLVMContextDispose"); mod_dispose = dlsym(ll, "LLVMDisposeModule");
        membuf = dlsym(ll, "LLVMCreateMemoryBufferWithMemoryRangeCopy"); membuf_dispose = dlsym(ll, "LLVMDisposeMemoryBuffer"); parse = dlsym(ll, "LLVMParseBitcodeInContext2");
        ready = rn_llvm_md_load(&rn_md, ll) && ctx_create && ctx_dispose && mod_dispose && membuf && membuf_dispose && parse;
    });
    if (!ready || bitcode.length < 8) return nil;
    void *ctx = ctx_create(), *mod = NULL;
    void *mb = membuf(bitcode.bytes, bitcode.length, "air");
    const int bad = parse(ctx, mb, &mod);                  // does not take the buffer
    membuf_dispose(mb);
    NSArray *out = nil;
    void *node = NULL, *f[RN_MD_MAX], *info[RN_MD_MAX], *a[RN_MD_MAX], *w[RN_MD_MAX];
    if (!bad && mod && rn_md.nmd_count(mod, "air.visible") == 1) {
        rn_md.nmd_ops(mod, "air.visible", &node);
        const unsigned nf = rn_md_node(node, f);
        unsigned ni = 0;
        for (unsigned i = 1; i < nf && !ni; i++) {
            ni = rn_md_node(f[i], info);
            if (ni && !(ni >= 2 && [rn_md_str(info[0]) isEqualToString:@"air.stitching_info"])) ni = 0;
        }
        RNType *ret = nil;
        if (ni && !info[1]) { ret = [RNType new]; ret->dt = 61; }         // void (no name in the headers)
        else if (ni && rn_md_node(info[1], w) >= 2) ret = rn_md_type(w[1], 0);
        NSMutableArray *args = ret ? [NSMutableArray array] : nil;
        for (unsigned i = 2; i < ni && args; i++) {
            const unsigned na = rn_md_node(info[i], a);           // an argument the source does not name has no third operand
            RNType *t = na >= 2 && rn_md_node(a[1], w) >= 2 ? rn_md_type(w[1], 0) : nil;
            if (!t) { args = nil; break; }
            RNArgument *x = [RNArgument new];
            // 18 a value, 28 a pointer or reference, 29 a struct: private values of MTLArgumentType, as measured
            const NSUInteger kind = t->dt == MTLDataTypeTexture ? MTLArgumentTypeTexture : t->dt == MTLDataTypeSampler ? MTLArgumentTypeSampler : t->dt == MTLDataTypePointer ? 28 : t->dt == MTLDataTypeStruct ? 29 : 18;
            x->d = @{@"type": @(kind), @"dataType": @(t->elem), @"textureType": @(t->tt), @"depth": @(t->depth), @"access": @(t->acc)};
            x->name_ = (na >= 3 ? rn_md_str(a[2]) : nil) ?: @"";
            x->desc = kind == MTLArgumentTypeSampler ? nil : t;
            [args addObject:x];
        }
        if (args) out = @[ret, args];
    }
    if (mod) mod_dispose(mod);
    ctx_dispose(ctx);
    if (!out) rn_log("visible function: no signature in its AIR (%lu bytes%s)", (unsigned long)bitcode.length, bad ? ", not readable" : "");
    return out;
}
static NSArray *rn_function_signature(id f, NSData *(^bitcode)(void)) {
    static char key;
    @synchronized (f) {
        id s = objc_getAssociatedObject(f, &key);
        if (!s) { s = rn_visible_signature(bitcode()) ?: (id)[NSNull null]; objc_setAssociatedObject(f, &key, s, OBJC_ASSOCIATION_RETAIN); }
        return s == [NSNull null] ? nil : s;
    }
}
@implementation RedNaviMTLFunction (RNVisibleReflection)
- (id)returnType { return type == MTLFunctionTypeVisible ? rn_function_signature(self, ^{ return self->bitcode; })[0] : nil; }
- (NSArray *)arguments { return type == MTLFunctionTypeVisible ? rn_function_signature(self, ^{ return self->bitcode; })[1] : nil; }
@end

// The functions of a library the base class made from source are Apple's own objects. Theirs answer first; ours only for a visible function of this device they have nothing for.
static void rn_install_visible_reflection(Class device) {
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        Class c = objc_getClass("_MTLFunctionInternal");
        for (unsigned i = 0; c && i < 2; i++) {
            SEL s = sel_registerName(i ? "arguments" : "returnType");
            Method m = class_getInstanceMethod(c, s);
            if (!m) continue;
            typedef id (*imp_get)(id, SEL);
            const imp_get orig = (imp_get)method_getImplementation(m);
            IMP mine = imp_implementationWithBlock(^id(id self) {
                id r = orig(self, s);
                if (r || [(id<MTLFunction>)self functionType] != MTLFunctionTypeVisible || ![(id)[(id<MTLFunction>)self device] isKindOfClass:device]) return r;
                return rn_function_signature(self, ^{ return rn_air_bitcode(self); })[i];
            });
            if (!class_addMethod(c, s, mine, method_getTypeEncoding(m))) method_setImplementation(m, mine);
        }
    });
}
