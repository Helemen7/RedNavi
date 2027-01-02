// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Helemen7

#import "rt.h"
#import <objc/message.h>

// MTLFunctionConstantValues has no public way to read back what was set: its class answers newIndexedConstantArray and newNamedConstantArray, whose elements have index or name, dataType and
// data. Where a macOS lacks them a specialization fails with a message, instead of ignoring the values.
static size_t rn_data_type_size(MTLDataType t) {
    static const struct { uint8_t first, bytes; } scalars[] = {        // each has its vectors of 2, 3 and 4 after it
        {MTLDataTypeFloat, 4}, {MTLDataTypeHalf, 2}, {MTLDataTypeInt, 4}, {MTLDataTypeUInt, 4}, {MTLDataTypeShort, 2}, {MTLDataTypeUShort, 2}, {MTLDataTypeChar, 1}, {MTLDataTypeUChar, 1},
        {MTLDataTypeBool, 1}, {81, 8}, {85, 8}};                       // long and ulong, by number: the SDK's names are newer than the deployment target
    for (size_t i = 0; i < sizeof scalars / sizeof scalars[0]; i++) if (t >= scalars[i].first && t < scalars[i].first + 4u) return scalars[i].bytes * (t - scalars[i].first + 1);
    return 0;
}
static NSArray<NSDictionary *> *rn_read_constants(MTLFunctionConstantValues *values, NSString **why) {
    SEL indexed = sel_registerName("newIndexedConstantArray"), named = sel_registerName("newNamedConstantArray");
    if (![values respondsToSelector:indexed] || ![values respondsToSelector:named]) { *why = @"this macOS does not let function constant values be read back"; return nil; }
    NSMutableArray *out = [NSMutableArray array];
    for (int k = 0; k < 2; k++) {
        id list = CFBridgingRelease(((void *(*)(id, SEL))objc_msgSend)(values, k ? named : indexed));      // "new": the array comes retained
        for (id v in list) {
            const MTLDataType t = ((MTLDataType (*)(id, SEL))objc_msgSend)(v, sel_registerName("dataType"));
            const void *p = ((const void *(*)(id, SEL))objc_msgSend)(v, sel_registerName("data"));
            const size_t n = rn_data_type_size(t);
            if (!n || !p) { *why = [NSString stringWithFormat:@"a function constant of data type %lu", (unsigned long)t]; return nil; }
            NSData *data = [NSData dataWithBytes:p length:n];
            if (k) [out addObject:@{@"name": ((NSString *(*)(id, SEL))objc_msgSend)(v, sel_registerName("name")), @"type": @(t), @"data": data}];
            else [out addObject:@{@"index": @(((NSUInteger (*)(id, SEL))objc_msgSend)(v, sel_registerName("index"))), @"type": @(t), @"data": data}];
        }
    }
    return out;
}

@interface RedNaviMTLLibrary (Twin)
- (id<MTLLibrary>)metalTwin;
- (void)setMetalTwin:(id<MTLLibrary>)x;
@end
static id<MTLLibrary> rn_metal_library(id<MTLDevice> d, dispatch_data_t data, NSError **error);
static id<MTLFunction> rn_metal_function(id<MTLFunction> f);

@implementation RedNaviMTLFunction {
@public
    uint32_t at;
    MTLFunctionType type;
    NSString *specialized;
    MTLFunctionConstantValues *values;      // as given, for Metal's twin of the function
    uint8_t hash[32];
    dispatch_once_t hashed;
    id<MTLFunction> twin;
    dispatch_once_t twinned;
    id returned;
    NSArray *parameters;
    dispatch_once_t signed_;
}
@synthesize label;
- (id<MTLDevice>)device { return lib.device; }
- (NSString *)name { return specialized ?: symbol; }
- (MTLFunctionType)functionType { return type; }
- (const void *)bitCodeHash {             // CoreImage keys its kernel cache on these 32 bytes and reads them without a NULL check
    dispatch_once(&hashed, ^{ rn_rt_library_hash(self->lib->l, self->at, self->hash); });
    return hash;
}
// What the function's metadata says is Metal's twin's to answer.
- (id<MTLFunction>)metalTwin {
    dispatch_once(&twinned, ^{ self->twin = rn_metal_function(self); });
    return twin;
}
- (id)ask:(SEL)s { return [(id)[self metalTwin] respondsToSelector:s] ? ((id (*)(id, SEL))objc_msgSend)(twin, s) : nil; }
- (MTLPatchType)patchType { return [self metalTwin].patchType; }
- (NSInteger)patchControlPointCount { return [self metalTwin] ? twin.patchControlPointCount : -1; }
- (NSArray<MTLVertexAttribute *> *)vertexAttributes { return [self ask:_cmd]; }
- (NSArray<MTLAttribute *> *)stageInputAttributes { return [self ask:_cmd]; }
- (NSDictionary<NSString *, MTLFunctionConstant *> *)functionConstantsDictionary { return [self ask:_cmd] ?: @{}; }
// CoreImage makes a kernel's parameters of these two, which are private, and reads them without a check for nil. The twin would ask the device's compiler for them.
- (void)readSignature { dispatch_once(&signed_, ^{ if (self->type == MTLFunctionTypeVisible) rn_stitching_signature(self->lib->l, self->at, &self->returned, &self->parameters); }); }
- (id)returnType { [self readSignature]; return returned; }
- (NSArray *)arguments { [self readSignature]; return parameters; }
- (NSArray *)functionConstants { return [self ask:_cmd]; }
- (BOOL)needsFunctionConstantValues { return [(id)[self metalTwin] respondsToSelector:_cmd] && ((BOOL (*)(id, SEL))objc_msgSend)(twin, _cmd); }
- (MTLFunctionOptions)options { return MTLFunctionOptionNone; }
- (NSUInteger)bitCodeFileSize { return 0; }
- (NSUInteger)bitCodeOffset { return 0; }
- (id)libraryData { return nil; }
@end

@implementation RedNaviMTLLibrary {
    id<MTLDevice> dev;
    NSArray<NSString *> *names;
    NSDictionary<NSString *, NSNumber *> *places;
@public
    NSData *bytes;
    id<MTLLibrary> twin;
    MTLLibraryType kind;
    NSString *install;
}
@synthesize label;
- (instancetype)initWithDevice:(id<MTLDevice>)d data:(NSData *)data error:(NSError **)error {
    if (error) *error = nil;              // CoreDisplay leaves it uninitialised and reads it after a success
    if (!(self = [super init])) return nil;
    dev = d;
    bytes = data;
    kind = MTLLibraryTypeExecutable;
    l = rn_rt_library_new(data.bytes, data.length);
    if (!l) { if (error) *error = rn_rt_nserror(MTLLibraryErrorDomain, MTLLibraryErrorUnsupported, @"unreadable library"); return nil; }
    const uint32_t n = rn_rt_library_count(l);
    NSMutableArray *list = [NSMutableArray arrayWithCapacity:n];
    NSMutableDictionary *at = [NSMutableDictionary dictionaryWithCapacity:n];
    for (uint32_t i = 0; i < n; i++) {
        const size_t bytes = rn_rt_library_name(l, i, NULL, 0);
        if (!bytes) continue;
        NSMutableData *text = [NSMutableData dataWithLength:bytes];
        rn_rt_library_name(l, i, text.mutableBytes, bytes);
        NSString *name = [NSString stringWithUTF8String:text.bytes];
        if (!name || at[name]) continue;
        at[name] = @(i);
        [list addObject:name];
    }
    names = list; places = at;
    return self;
}
- (void)dealloc { rn_rt_library_free(l); }
- (id<MTLDevice>)device { return dev; }
- (NSArray<NSString *> *)functionNames { return names; }
- (NSArray<NSString *> *)externFunctionNames { return @[]; }
- (void)setMetalTwin:(id<MTLLibrary>)x { twin = x; }
- (id<MTLLibrary>)metalTwin {
    @synchronized (self) {
        if (!twin) {
            NSData *held = bytes;
            dispatch_data_t data = dispatch_data_create(held.bytes, held.length, NULL, ^{ (void)held; });
            NSError *e = nil;
            twin = rn_metal_library(dev, data, &e);
            if (!twin) rn_log("Metal's library of the same data: %s", e.localizedDescription.UTF8String);
        }
        return twin;
    }
}
- (MTLLibraryType)type { return kind; }
- (NSString *)installName { return install; }
- (id<MTLFunction>)newFunctionWithName:(NSString *)name {
    NSNumber *i = name ? places[name] : nil;
    if (!i) { rn_log("function %s: not in the library", name.UTF8String); return nil; }
    RedNaviMTLFunction *f = [RedNaviMTLFunction new];
    f->lib = self; f->symbol = name; f->at = i.unsignedIntValue;
    f->type = (MTLFunctionType)rn_rt_library_type(l, f->at);
    return f;
}
- (id<MTLFunction>)newFunctionWithName:(NSString *)name constantValues:(MTLFunctionConstantValues *)values error:(NSError **)error {
    if (error) *error = nil;
    RedNaviMTLFunction *f = (RedNaviMTLFunction *)[self newFunctionWithName:name];
    NSString *why = f ? nil : [NSString stringWithFormat:@"Function %@ was not found in the library", name];
    if (f) f->constants = values ? rn_read_constants(values, &why) : @[];
    if (f) f->values = [values copy];
    if (!why) return f;
    if (error) *error = [NSError errorWithDomain:MTLLibraryErrorDomain code:f ? MTLLibraryErrorCompileFailure : MTLLibraryErrorFunctionNotFound userInfo:@{NSLocalizedDescriptionKey: why}];
    return nil;
}
- (void)newFunctionWithName:(NSString *)name constantValues:(MTLFunctionConstantValues *)values completionHandler:(void (^)(id<MTLFunction>, NSError *))handler {
    NSError *e = nil;
    id<MTLFunction> f = [self newFunctionWithName:name constantValues:values error:&e];
    handler(f, e);
}
- (id<MTLFunction>)newFunctionWithDescriptor:(MTLFunctionDescriptor *)d error:(NSError **)error {
    RedNaviMTLFunction *f = (RedNaviMTLFunction *)(d.constantValues ? [self newFunctionWithName:d.name constantValues:d.constantValues error:error] : [self newFunctionWithName:d.name]);
    if (f && d.specializedName.length) f->specialized = [d.specializedName copy];
    if (!d.constantValues && error) *error = f ? nil : [NSError errorWithDomain:MTLLibraryErrorDomain code:MTLLibraryErrorFunctionNotFound
                                                                       userInfo:@{NSLocalizedDescriptionKey: [NSString stringWithFormat:@"Function %@ was not found in the library", d.name]}];
    return f;
}
- (void)newFunctionWithDescriptor:(MTLFunctionDescriptor *)d completionHandler:(void (^)(id<MTLFunction>, NSError *))handler {
    NSError *e = nil;
    id<MTLFunction> f = [self newFunctionWithDescriptor:d error:&e];
    handler(f, e);
}
@end

// Metal's own classes, over the same device: they make the libraries whose AIR Metal's compiler service writes.
static Class rn_super;
static id<MTLLibrary> rn_metal_library(id<MTLDevice> d, dispatch_data_t data, NSError **error) {
    SEL s = @selector(newLibraryWithData:error:);
    IMP make = class_getMethodImplementation(rn_super, s);
    return CFBridgingRelease(((void *(*)(id, SEL, dispatch_data_t, NSError **))make)(d, s, data, error));
}

// Metal's twin of one of the plug-in's functions, with the same constants and name; another's function as it is.
static id<MTLFunction> rn_metal_function(id<MTLFunction> f) {
    if (![(id)f isKindOfClass:[RedNaviMTLFunction class]]) return f;
    RedNaviMTLFunction *own = (RedNaviMTLFunction *)f;
    id<MTLLibrary> twin = [own->lib metalTwin];
    MTLFunctionDescriptor *d = [MTLFunctionDescriptor functionDescriptor];
    d.name = own->symbol;
    d.constantValues = own->values;
    d.specializedName = own->specialized;
    NSError *e = nil;
    id<MTLFunction> made = own->values || own->specialized ? [twin newFunctionWithDescriptor:d error:&e] : [twin newFunctionWithName:own->symbol];
    if (!made) rn_log("Metal's twin of %s: %s", own->symbol.UTF8String, e.localizedDescription.UTF8String);
    return made;
}

// A library that Metal's compiler service wrote (from source, or stitched) as one of ours, from the metallib it holds; Metal's own object stays as the twin. So its
// functions keep their constant values and can be linked. A library whose contents cannot be read stays Metal's.
static id rn_own_library(id<MTLLibrary> made, id<MTLDevice> d) {
    if (!made || (made.type != MTLLibraryTypeExecutable && made.type != MTLLibraryTypeDynamic) || ![(id)made respondsToSelector:sel_registerName("libraryDataContents")]) return made;
    NSData *data = ((id (*)(id, SEL))objc_msgSend)(made, sel_registerName("libraryDataContents"));
    if (![data isKindOfClass:[NSData class]] || !data.length) return made;
    NSError *e = nil;
    RedNaviMTLLibrary *own = [[RedNaviMTLLibrary alloc] initWithDevice:d data:data error:&e];
    if (!own) { rn_log("a library from source: %s", e.localizedDescription.UTF8String); return made; }
    [own setMetalTwin:made];
    own.label = made.label;
    own->kind = made.type;
    own->install = [made.installName copy];
    return own;
}

// newLibraryWithSource:options:error: and its asynchronous form: Metal's, then ours from what it made.
static id rn_source_library(id self, NSString *source, MTLCompileOptions *options, NSError **error) {
    SEL s = sel_registerName("newLibraryWithSource:options:error:");
    IMP make = class_getMethodImplementation(rn_super, s);
    NSError *e = nil;
    id library = CFBridgingRelease(((void *(*)(id, SEL, id, id, NSError **))make)(self, s, source, options, &e));
    if (error) *error = e;                  // with a library it holds the warnings
    return rn_own_library(library, self);
}

static NSArray *rn_metal_functions(NSArray<id<MTLFunction>> *of, NSError **error) {
    NSMutableArray *out = [NSMutableArray new];
    for (id<MTLFunction> f in of) {
        id<MTLFunction> m = rn_metal_function(f);
        if (!m) {
            if (error) *error = [NSError errorWithDomain:MTLLibraryErrorDomain code:MTLLibraryErrorCompileFailure userInfo:@{NSLocalizedDescriptionKey: @"a stitched function could not be read"}];
            return nil;
        }
        [out addObject:m];
    }
    return out;
}

// newLibraryWithDAG:functions:error: (private): MetalPerformanceShaders stitches the pieces of its kernels with it, from a graph written as text. It asks again at every encode, so the
// libraries are kept, by the text and the functions with their constants.
static id rn_dag_library(id self, NSString *dag, NSArray<id<MTLFunction>> *of, NSError **error) {
    static NSCache<NSArray *, id> *kept;
    static dispatch_once_t once;
    dispatch_once(&once, ^{ kept = [NSCache new]; kept.countLimit = 4096; });
    if (error) *error = nil;
    NSMutableArray *key = [NSMutableArray arrayWithObjects:[dag copy] ?: @"", self, nil];
    for (id<MTLFunction> f in of) {
        RedNaviMTLFunction *own = [(id)f isKindOfClass:[RedNaviMTLFunction class]] ? (RedNaviMTLFunction *)f : nil;
        if (own) [key addObjectsFromArray:@[own->lib, own->symbol, own->specialized ?: @"", own->constants ?: @[]]];
        else [key addObject:f];
    }
    id library = [kept objectForKey:key];
    if (library) return library;
    NSArray *functions = rn_metal_functions(of, error);
    if (!functions) return nil;
    SEL s = sel_registerName("newLibraryWithDAG:functions:error:");
    IMP make = class_getMethodImplementation(rn_super, s);
    NSError *e = nil;
    library = rn_own_library(CFBridgingRelease(((void *(*)(id, SEL, id, id, NSError **))make)(self, s, dag, functions, &e)), self);
    if (library) [kept setObject:library forKey:key];
    else { rn_log("library of a DAG: %s", e.localizedDescription.UTF8String); if (error) *error = e; }
    return library;
}

// A dynamic library is a library of type dynamic, made installable into pipelines. It keeps the metallib bytes so it can be serialized and loaded back.
@interface RedNaviMTLDynamicLibrary : NSObject <MTLDynamicLibrary> {
@public
    id<MTLDevice> dev;
    NSData *bytes;
    NSString *install;
}
@end
@implementation RedNaviMTLDynamicLibrary
@synthesize label;
- (instancetype)initWithDevice:(id<MTLDevice>)d bytes:(NSData *)data installName:(NSString *)name error:(NSError **)error {
    if (error) *error = nil;
    if (!data.length) {
        if (error) *error = [NSError errorWithDomain:MTLDynamicLibraryDomain code:MTLDynamicLibraryErrorInvalidFile userInfo:@{NSLocalizedDescriptionKey: @"the library has no contents"}];
        return nil;
    }
    if (!(self = [super init])) return nil;
    dev = d;
    bytes = [data copy];
    install = [name copy] ?: @"";
    return self;
}
- (id<MTLDevice>)device { return dev; }
- (NSString *)installName { return install; }
- (BOOL)serializeToURL:(NSURL *)url error:(NSError **)error {
    NSDictionary *payload = @{@"RedNaviDynamicLibrary": @1, @"installName": install ?: @"", @"library": bytes ?: [NSData data]};
    NSData *file = [NSPropertyListSerialization dataWithPropertyList:payload format:NSPropertyListBinaryFormat_v1_0 options:0 error:error];
    return file && [file writeToURL:url options:NSDataWritingAtomic error:error];
}
@end

static NSData *rn_library_data(id<MTLLibrary> library) {
    if ([(id)library isKindOfClass:[RedNaviMTLLibrary class]]) return ((RedNaviMTLLibrary *)library)->bytes;
    if ([(id)library respondsToSelector:sel_registerName("libraryDataContents")]) {
        id data = ((id (*)(id, SEL))objc_msgSend)(library, sel_registerName("libraryDataContents"));
        if ([data isKindOfClass:[NSData class]]) return data;
    }
    return nil;
}

static RedNaviMTLDynamicLibrary *rn_dynamic_from_library(id<MTLDevice> self, id<MTLLibrary> library, NSError **error) {
    if (error) *error = nil;
    if (!library) {
        if (error) *error = [NSError errorWithDomain:MTLDynamicLibraryDomain code:MTLDynamicLibraryErrorInvalidFile userInfo:@{NSLocalizedDescriptionKey: @"no library"}];
        return nil;
    }
    if (library.type != MTLLibraryTypeDynamic) {
        if (error) *error = [NSError errorWithDomain:MTLDynamicLibraryDomain code:MTLDynamicLibraryErrorInvalidFile userInfo:@{NSLocalizedDescriptionKey: @"the library is not a dynamic library"}];
        return nil;
    }
    NSData *data = rn_library_data(library);
    if (!data.length) {
        if (error) *error = [NSError errorWithDomain:MTLDynamicLibraryDomain code:MTLDynamicLibraryErrorInvalidFile userInfo:@{NSLocalizedDescriptionKey: @"the dynamic library has no contents"}];
        return nil;
    }
    return [[RedNaviMTLDynamicLibrary alloc] initWithDevice:self bytes:data installName:library.installName error:error];
}

static RedNaviMTLDynamicLibrary *rn_dynamic_from_url(id<MTLDevice> self, NSURL *url, NSError **error) {
    if (error) *error = nil;
    NSData *file = [NSData dataWithContentsOfURL:url options:0 error:error];
    if (!file) {
        if (error && !*error) *error = [NSError errorWithDomain:MTLDynamicLibraryDomain code:MTLDynamicLibraryErrorInvalidFile userInfo:@{NSLocalizedDescriptionKey: @"the file cannot be read"}];
        return nil;
    }
    NSDictionary *payload = [NSPropertyListSerialization propertyListWithData:file options:0 format:NULL error:NULL];
    if ([payload isKindOfClass:NSDictionary.class] && [payload[@"RedNaviDynamicLibrary"] isEqual:@1] && [payload[@"library"] isKindOfClass:NSData.class]) {
        NSString *install = [payload[@"installName"] isKindOfClass:NSString.class] ? payload[@"installName"] : @"";
        return [[RedNaviMTLDynamicLibrary alloc] initWithDevice:self bytes:payload[@"library"] installName:install error:error];
    }
    if (error) *error = [NSError errorWithDomain:MTLDynamicLibraryDomain code:MTLDynamicLibraryErrorInvalidFile userInfo:@{NSLocalizedDescriptionKey: @"the file is not a dynamic library of this driver"}];
    return nil;
}

BOOL rn_preloaded_libraries_unsupported(id desc, NSError **error) {
    static SEL sels[3];
    static const char *names[] = {"preloadedLibraries", "vertexPreloadedLibraries", "fragmentPreloadedLibraries"};
    for (int i = 0; i < 3; i++) {
        if (!sels[i]) sels[i] = sel_registerName(names[i]);
        if (![(id)desc respondsToSelector:sels[i]]) continue;
        NSArray *libs = ((NSArray *(*)(id, SEL))objc_msgSend)(desc, sels[i]);
        if (libs.count == 0) continue;
        if (error) *error = rn_rt_nserror(MTLDynamicLibraryDomain, MTLDynamicLibraryErrorUnsupported,
                                          [NSString stringWithFormat:@"preloaded dynamic libraries are not supported yet (%s)", names[i]]);
        return YES;
    }
    return NO;
}

void rn_dynamic_install(Class k, Class sup) {
    rn_make(k, sup, "newDynamicLibrary:error:", "@32@0:8@16^@24", ^uintptr_t(id self, id library, NSError **e) {
        return GIVE(rn_dynamic_from_library(self, library, e));
    });
    rn_make(k, sup, "newDynamicLibraryWithURL:error:", "@32@0:8@16^@24", ^uintptr_t(id self, NSURL *url, NSError **e) {
        return GIVE(rn_dynamic_from_url(self, url, e));
    });
}

// Stitching is Metal's own work: its compiler service writes the stitched function's AIR, from functions of its own classes. The library that comes out is Metal's, and a
// pipeline takes its functions as it takes those of a library compiled from source.
void rn_stitch_install(Class k, Class sup) {
    rn_super = sup;
    SEL s = sel_registerName("newLibraryWithStitchedDescriptor:error:");
    id (^stitch)(id, MTLStitchedLibraryDescriptor *, NSError **) = ^id(id self, MTLStitchedLibraryDescriptor *d, NSError **error) {
        MTLStitchedLibraryDescriptor *twins = [d copy];
        NSArray *functions = rn_metal_functions(d.functions, error);
        if (!functions) return nil;
        twins.functions = functions;
        IMP make = class_getMethodImplementation(rn_super, s);
        NSError *e = nil;
        id library = CFBridgingRelease(((void *(*)(id, SEL, id, NSError **))make)(self, s, twins, &e));
        if (!library) rn_log("stitched library: %s", e.localizedDescription.UTF8String);
        if (error) *error = e;
        return rn_own_library(library, self);
    };
    rn_make(k, sup, "newLibraryWithSource:options:error:", "@40@0:8@16@24^@32", ^uintptr_t(id self, NSString *source, id options, NSError **e) {
        return GIVE(rn_source_library(self, source, options, e));
    });
    rn_make(k, sup, "newLibraryWithSource:options:completionHandler:", "v40@0:8@16@24@?32", ^(id self, NSString *source, MTLCompileOptions *options, void (^handler)(id<MTLLibrary>, NSError *)) {
        NSString *text = [source copy];
        MTLCompileOptions *as = [options copy];
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
            NSError *e = nil;
            id library = rn_source_library(self, text, as, &e);
            handler(library, e);
        });
    });
    rn_make(k, sup, "newLibraryWithDAG:functions:error:", "@40@0:8@16@24^@32", ^uintptr_t(id self, id dag, NSArray *functions, NSError **e) {
        return GIVE(rn_dag_library(self, dag, functions, e));
    });
    rn_make(k, sup, sel_getName(s), "@32@0:8@16^@24", ^uintptr_t(id self, id d, NSError **e) { return GIVE(stitch(self, d, e)); });
    rn_make(k, sup, "newLibraryWithStitchedDescriptor:completionHandler:", "v32@0:8@16@?24", ^(id self, id d, void (^handler)(id<MTLLibrary>, NSError *)) {
        NSError *e = nil;
        id library = stitch(self, d, &e);
        handler(library, e);
    });
}

// A function as one of ours. Metal's own objects (of a library that stayed Metal's) have AIR as their bitcodeData.
// TODO: the constant values such a function was specialized with are not in its bitcode, and are not carried over.
RedNaviMTLFunction *rn_own_function(id<MTLFunction> f, id<MTLDevice> d) {
    if ([(id)f isKindOfClass:[RedNaviMTLFunction class]]) return (RedNaviMTLFunction *)f;
    static const char own_key;      // made once a function: the runtime knows a linked function again by it
    RedNaviMTLFunction *kept = f ? objc_getAssociatedObject(f, &own_key) : nil;
    if (kept) return kept;
    if (![(id)f respondsToSelector:sel_registerName("bitcodeData")]) return nil;
    id held = ((id (*)(id, SEL))objc_msgSend)(f, sel_registerName("bitcodeData"));
    const void *p = NULL;
    size_t n = 0;
    dispatch_data_t whole = held && ![held isKindOfClass:[NSData class]] ? dispatch_data_create_map(held, &p, &n) : nil;
    NSData *air = whole ? [[NSData alloc] initWithBytesNoCopy:(void *)p length:n deallocator:^(void *b, NSUInteger length) { (void)whole; }] : held;
    // bitcodeType 1: an OpenGL function, whose data is the request for its AIR (gl.m). Its module names the entry.
    const BOOL gl = [(id)f respondsToSelector:sel_registerName("bitcodeType")] && ((NSUInteger (*)(id, SEL))objc_msgSend)(f, sel_registerName("bitcodeType")) == 1;
    if (gl) air = rn_gl_bitcode([air copy]);
    NSError *why = nil;
    RedNaviMTLLibrary *library = air.length ? [[RedNaviMTLLibrary alloc] initWithDevice:d data:air error:&why] : nil;
    RedNaviMTLFunction *own = (RedNaviMTLFunction *)[library newFunctionWithName:gl ? library.functionNames.firstObject : f.name];
    if (own) own->gl = gl;
    if (!own) rn_log("function %s%s is not usable, %lu bytes of AIR: %s", gl ? "of OpenGL, " : "", f.name.UTF8String ?: "-", (unsigned long)air.length,
                     why ? why.localizedDescription.UTF8String : library ? "its library lacks it" : "no library");
    if (own && f.functionConstantsDictionary.count) rn_log("function %s from source: its constant values are not carried over", f.name.UTF8String);
    if (own) objc_setAssociatedObject(f, &own_key, own, OBJC_ASSOCIATION_RETAIN);
    return own;
}

// A string's bytes for as long as `held` lives: -UTF8String promises them for the autorelease pool only.
static const char *rn_kept_string(NSString *s, NSMutableArray *held) {
    if (!s) return NULL;
    NSData *bytes = [NSData dataWithBytes:s.UTF8String length:strlen(s.UTF8String) + 1];
    [held addObject:bytes];
    return bytes.bytes;
}
// The function's constant values as the runtime takes them, in `store`; answers their number.
static uint32_t rn_constants(RedNaviMTLFunction *f, NSMutableData *store, NSMutableArray *held) {
    const NSUInteger n = f->constants.count;
    store.length = sizeof(rn_rt_constant) * MAX(n, 1u);
    rn_rt_constant *k = store.mutableBytes;
    for (NSUInteger i = 0; i < n; i++) {
        NSDictionary *v = f->constants[i];       // the bytes are the function's, which `held` has
        NSData *data = v[@"data"];
        k[i] = (rn_rt_constant){v[@"index"] ? [v[@"index"] intValue] : -1, rn_kept_string(v[@"name"], held), [v[@"type"] unsignedIntValue], data.bytes, data.length};
    }
    return (uint32_t)n;
}

rn_rt_function rn_describe_function(RedNaviMTLFunction *f, NSMutableArray *held) {
    NSMutableData *store = [NSMutableData new];
    const uint32_t n = rn_constants(f, store, held);
    [held addObject:f];
    [held addObject:store];
    return (rn_rt_function){.library = f->lib->l, .name = rn_kept_string(f->symbol, held), .constants = store.bytes, .nconstants = n, .specialized = f->constants != nil,
                            .specialized_name = rn_kept_string(f->specialized, held)};
}

// MTLLinkedFunctions.groups is not passed on: it only names, among the functions linked here, those a call site may reach (MSL's [[function_groups]]), a hint to the compiler
// that the translator does not need.
BOOL rn_link(rn_rt_function *out, id linkedFunctions, id<MTLDevice> d, NSMutableArray *held) {
    MTLLinkedFunctions *l = linkedFunctions;
    NSArray *lists[3] = {l.functions, nil, l.binaryFunctions};
    if (@available(macOS 12.0, *)) lists[1] = l.privateFunctions;
    const NSUInteger total = lists[0].count + lists[1].count + lists[2].count;
    if (!total) return YES;
    NSMutableData *store = [NSMutableData dataWithLength:total * sizeof(rn_rt_function)];
    rn_rt_function *k = store.mutableBytes;
    for (int i = 0; i < 3; i++)
        for (id<MTLFunction> f in lists[i]) {
            RedNaviMTLFunction *own = rn_own_function(f, d);
            if (!own) return NO;
            *k++ = rn_describe_function(own, held);
        }
    [held addObject:store];
    out->linked = store.bytes;
    out->nfunctions = (uint32_t)lists[0].count; out->nprivate = (uint32_t)lists[1].count; out->nbinary = (uint32_t)lists[2].count;
    return YES;
}

@implementation RedNaviMTLComputePipelineState {
    id<MTLDevice> dev;
    NSString *label;
    uint32_t max, width, memory;
    RedNaviMTLFunction *function;       // for the reflection, with `described` and what that points at
    rn_rt_function described;
    NSArray *held;
    rn_rt_compute_options limits;
    BOOL indirect;
    RNWrites writes;
    dispatch_once_t writesOnce;
}
- (RNWrites)textureWrites {
    dispatch_once(&writesOnce, ^{ self->writes = rn_texture_writes(self.reflection.bindings); });
    return writes;
}
+ (instancetype)pipelineWithDevice:(id<MTLDevice>)d descriptor:(MTLComputePipelineDescriptor *)desc options:(NSUInteger)options error:(NSError **)error {
    if (error) *error = nil;
    if (rn_preloaded_libraries_unsupported(desc, error)) return nil;
    RedNaviMTLFunction *f = rn_own_function(desc.computeFunction, d);
    if (!f) {
        if (error) *error = [NSError errorWithDomain:MTLLibraryErrorDomain code:MTLLibraryErrorUnsupported userInfo:@{NSLocalizedDescriptionKey: @"the function is not from this device's libraries"}];
        return nil;
    }
    NSMutableArray *held = [NSMutableArray new];
    rn_rt_function function = rn_describe_function(f, held);
    if (!rn_link(&function, desc.linkedFunctions, d, held)) {
        if (error) *error = [NSError errorWithDomain:MTLLibraryErrorDomain code:MTLLibraryErrorUnsupported userInfo:@{NSLocalizedDescriptionKey: @"a linked function is not from this device's libraries"}];
        return nil;
    }
    const rn_rt_compute_options o = {rn_u32(desc.maxTotalThreadsPerThreadgroup), desc.threadGroupSizeIsMultipleOfThreadExecutionWidth};
    NSError *missed = nil;
    if (rn_archive_missed(options, desc.binaryArchives, ^{ return rn_compute_key(&function, &o); }, &missed)) {
        if (error) *error = missed;
        return nil;
    }
    __block rn_rt_compute_pipeline *p = NULL;
    __block NSError *compileErr = nil;
    rn_on_big_stack(^{
        p = rn_rt_compute_pipeline_new(rn_rt(), &function, &o);
        if (!p) compileErr = rn_rt_nserror(MTLLibraryErrorDomain, MTLLibraryErrorCompileFailure,
                                           [NSString stringWithFormat:@"compute pipeline %@", f->symbol]);
    });
    if (!p) {
        rn_log("%s", compileErr.localizedDescription.UTF8String);
        if (error) *error = compileErr;
        return nil;
    }
    RedNaviMTLComputePipelineState *s = [self new];
    s->p = p; s->dev = d; s->function = f; s->described = function; s->held = held; s->limits = o; s->indirect = desc.supportIndirectCommandBuffers; s->label = [desc.label copy];
    rn_rt_compute_pipeline_limits(p, &s->max, &s->width, &s->memory);
    return s;
}
- (void)dealloc { rn_rt_compute_pipeline_free(p); }
- (id<MTLDevice>)device { return dev; }
- (NSString *)label { return label; }
- (NSUInteger)maxTotalThreadsPerThreadgroup { return max; }
- (NSUInteger)threadExecutionWidth { return width; }
- (NSUInteger)staticThreadgroupMemoryLength { return memory; }
- (BOOL)supportIndirectCommandBuffers { return indirect; }
- (NSData *)archiveKey { return rn_compute_key(&described, &limits); }
- (MTLComputePipelineReflection *)reflection { return rn_compute_reflection(rn_function_json(&described), function); }
- (MTLShaderValidation)shaderValidation { return MTLShaderValidationDisabled; }
- (MTLSize)requiredThreadsPerThreadgroup { return MTLSizeMake(0, 0, 0); }
- (NSUInteger)allocatedSize { return 0; }
- (MTLResourceID)gpuResourceID { return (MTLResourceID){0}; }
@end
