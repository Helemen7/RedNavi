// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Helemen7

// MTLBinaryArchive. The code itself is in the runtime's own cache on disk, which every pipeline goes into and comes from: an archive here compiles what is added to it, and remembers
// which pipelines those were, by a digest of the functions' AIR and the state they were compiled with. That is what a lookup, and MTLPipelineOptionFailOnBinaryArchiveMiss, ask for.
// The file is a property list of ours. An archive that Metal wrote for another driver cannot be opened, which applications have to expect after any driver update; and one of ours from
// another card opens empty. Where the cache was deleted, a pipeline found in an archive is compiled again.
#import "rt.h"
#import <CommonCrypto/CommonDigest.h>

static void rn_digest_text(CC_SHA256_CTX *c, const char *s) {
    if (!s) s = "";
    CC_SHA256_Update(c, s, (CC_LONG)strlen(s) + 1);
}
static void rn_digest_function(CC_SHA256_CTX *c, const rn_rt_function *f) {
    uint8_t air[32] = {0};
    if (f->name) {
        const size_t room = strlen(f->name) + 2;
        char *name = malloc(room);
        const uint32_t n = rn_rt_library_count(f->library);
        for (uint32_t i = 0; name && i < n; i++) {
            rn_rt_library_name(f->library, i, name, room);
            if (strcmp(name, f->name)) continue;
            rn_rt_library_hash(f->library, i, air);
            break;
        }
        free(name);
    }
    const uint32_t numbers[] = {f->name != NULL, f->nconstants, f->specialized, f->nfunctions, f->nprivate, f->nbinary};
    CC_SHA256_Update(c, air, sizeof air);
    CC_SHA256_Update(c, numbers, sizeof numbers);
    rn_digest_text(c, f->name);
    rn_digest_text(c, f->specialized_name);
    for (uint32_t i = 0; i < f->nconstants; i++) {
        const rn_rt_constant *k = &f->constants[i];
        const uint64_t what[] = {(uint64_t)(int64_t)k->index, k->data_type, k->size};
        CC_SHA256_Update(c, what, sizeof what);
        rn_digest_text(c, k->name);
        CC_SHA256_Update(c, k->data, (CC_LONG)k->size);
    }
    for (uint32_t i = 0; i < f->nfunctions + f->nprivate + f->nbinary; i++) rn_digest_function(c, &f->linked[i]);
}
static NSData *rn_digest_end(CC_SHA256_CTX *c) {
    NSMutableData *out = [NSMutableData dataWithLength:CC_SHA256_DIGEST_LENGTH];
    CC_SHA256_Final(out.mutableBytes, c);
    return out;
}
static NSData *rn_function_key(const rn_rt_function *f) {
    CC_SHA256_CTX c;
    CC_SHA256_Init(&c);
    rn_digest_text(&c, "function");
    rn_digest_function(&c, f);
    return rn_digest_end(&c);
}
NSData *rn_compute_key(const rn_rt_function *f, const rn_rt_compute_options *o) {
    CC_SHA256_CTX c;
    CC_SHA256_Init(&c);
    rn_digest_text(&c, "compute");
    rn_digest_function(&c, f);
    CC_SHA256_Update(&c, o, sizeof *o);
    return rn_digest_end(&c);
}
NSData *rn_render_key(const rn_rt_render_desc *d) {
    CC_SHA256_CTX c;
    CC_SHA256_Init(&c);
    rn_digest_text(&c, "render");
    const rn_rt_function *stages[] = {&d->vertex, &d->fragment, &d->object, &d->mesh};
    for (int i = 0; i < 4; i++) rn_digest_function(&c, stages[i]);
    CC_SHA256_Update(&c, &d->nattributes, sizeof d->nattributes);
    CC_SHA256_Update(&c, d->attributes, d->nattributes * (CC_LONG)sizeof *d->attributes);
    CC_SHA256_Update(&c, &d->nlayouts, sizeof d->nlayouts);
    CC_SHA256_Update(&c, d->layouts, d->nlayouts * (CC_LONG)sizeof *d->layouts);
    // From the colours to the private state everything is a 32-bit number, so there is no padding between them.
    CC_SHA256_Update(&c, d->color, (CC_LONG)(offsetof(rn_rt_render_desc, max_mesh_groups) + sizeof d->max_mesh_groups - offsetof(rn_rt_render_desc, color)));
    const rn_rt_private_state *p = &d->private_state;
    CC_SHA256_Update(&c, p, offsetof(rn_rt_private_state, sample_mask));
    CC_SHA256_Update(&c, &p->sample_mask, sizeof p->sample_mask);
    return rn_digest_end(&c);
}

static BOOL rn_archive_fail(NSError **error, MTLBinaryArchiveError code, NSString *what) {
    if (error) *error = [NSError errorWithDomain:MTLBinaryArchiveDomain code:code userInfo:@{NSLocalizedDescriptionKey: what}];
    return NO;
}

@interface RedNaviMTLBinaryArchive : NSObject <MTLBinaryArchive> {
@public
    id<MTLDevice> dev;
    NSMutableSet<NSData *> *keys;
}
@end
@implementation RedNaviMTLBinaryArchive
@synthesize label;
+ (instancetype)archiveWithDevice:(id<MTLDevice>)d url:(NSURL *)url error:(NSError **)error {
    if (error) *error = nil;
    RedNaviMTLBinaryArchive *a = [self new];
    a->dev = d; a->keys = [NSMutableSet new];
    if (!url) return a;
    NSData *file = [NSData dataWithContentsOfURL:url options:0 error:NULL];
    NSDictionary *held = file ? [NSPropertyListSerialization propertyListWithData:file options:0 format:NULL error:NULL] : nil;
    NSArray *entries = [held isKindOfClass:NSDictionary.class] && [held[@"RedNaviArchive"] isEqual:@1] ? held[@"entries"] : nil;
    if (![entries isKindOfClass:NSArray.class]) {
        rn_archive_fail(error, MTLBinaryArchiveErrorInvalidFile, file ? @"the file is not a binary archive of this driver" : @"the file cannot be read");
        return nil;
    }
    if ([held[@"device"] isEqual:d.name]) for (id k in entries) if ([k isKindOfClass:NSData.class]) [a->keys addObject:k];
    return a;
}
- (id<MTLDevice>)device { return dev; }
- (BOOL)has:(NSData *)key { @synchronized (keys) { return [keys containsObject:key]; } }
- (BOOL)add:(NSData *)key { if (key) @synchronized (keys) { [keys addObject:key]; } return key != nil; }
- (BOOL)addComputePipelineFunctionsWithDescriptor:(MTLComputePipelineDescriptor *)x error:(NSError **)error {
    return [self add:[(RedNaviMTLComputePipelineState *)[dev newComputePipelineStateWithDescriptor:x options:MTLPipelineOptionNone reflection:nil error:error] archiveKey]];
}
- (BOOL)addRenderPipelineFunctionsWithDescriptor:(MTLRenderPipelineDescriptor *)x error:(NSError **)error {
    return [self add:[(RedNaviMTLRenderPipelineState *)[dev newRenderPipelineStateWithDescriptor:x options:MTLPipelineOptionNone reflection:nil error:error] archiveKey]];
}
- (BOOL)addMeshRenderPipelineFunctionsWithDescriptor:(MTLMeshRenderPipelineDescriptor *)x error:(NSError **)error API_AVAILABLE(macos(13.0)) {
    return [self add:[(RedNaviMTLRenderPipelineState *)[dev newRenderPipelineStateWithMeshDescriptor:x options:MTLPipelineOptionNone reflection:nil error:error] archiveKey]];
}
- (BOOL)addTileRenderPipelineFunctionsWithDescriptor:(MTLTileRenderPipelineDescriptor *)x error:(NSError **)error {
    return rn_archive_fail(error, MTLBinaryArchiveErrorCompilationFailure, @"this device has no tile shaders");
}
// The function's code is made with the pipeline that links it; here it is only checked.
- (BOOL)addFunctionWithDescriptor:(MTLFunctionDescriptor *)x library:(id<MTLLibrary>)library error:(NSError **)error {
    RedNaviMTLFunction *f = rn_own_function([library newFunctionWithDescriptor:x error:error], dev);
    if (!f) return NO;
    NSMutableArray *held = [NSMutableArray new];
    const rn_rt_function described = rn_describe_function(f, held);
    return [self add:rn_function_key(&described)];
}
- (BOOL)addLibraryWithDescriptor:(MTLStitchedLibraryDescriptor *)x error:(NSError **)error { return [dev newLibraryWithStitchedDescriptor:x error:error] != nil; }
- (BOOL)serializeToURL:(NSURL *)url error:(NSError **)error {
    NSArray *entries;
    @synchronized (keys) { entries = keys.allObjects; }
    NSData *file = [NSPropertyListSerialization dataWithPropertyList:@{@"RedNaviArchive": @1, @"device": dev.name, @"entries": entries} format:NSPropertyListBinaryFormat_v1_0 options:0 error:error];
    return file && [file writeToURL:url options:NSDataWritingAtomic error:error];
}
@end

BOOL rn_archive_missed(NSUInteger options, NSArray *archives, NSData *(^key)(void), NSError *__strong *error) {
    if (!(options & MTLPipelineOptionFailOnBinaryArchiveMiss)) return NO;
    NSData *wanted = archives.count ? key() : nil;
    for (RedNaviMTLBinaryArchive *a in archives) if ([a isKindOfClass:[RedNaviMTLBinaryArchive class]] && [a has:wanted]) return NO;
    if (error) *error = [NSError errorWithDomain:MTLLibraryErrorDomain code:MTLLibraryErrorCompileFailure userInfo:@{NSLocalizedDescriptionKey: @"no binary archive has the pipeline"}];
    return YES;
}

void rn_archive_install(Class k, Class sup) {
    rn_make(k, sup, "newBinaryArchiveWithDescriptor:error:", "@32@0:8@16^@24", ^uintptr_t(id self, MTLBinaryArchiveDescriptor *x, NSError **error) {
        return GIVE([RedNaviMTLBinaryArchive archiveWithDevice:self url:x.url error:error]);
    });
}
