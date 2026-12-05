// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors
//
// Metal 3 visible function tables for compute pipelines: -functionHandleWithFunction: and -newVisibleFunctionTableWithDescriptor: of the pipeline state, -setFunction:atIndex: of
// the table, -setVisibleFunctionTable:atBufferIndex: of the encoder. The design follows the function table work of darrenintr's fork (credited in the README), written again for
// this plug-in's classes and for the translator's runtime tables.
//
// How it works: a pipeline is built from the kernel linked with all the functions of its MTLLinkedFunctions (rn_linked_kernel, rn_air_link_runtime). The function at position k
// of that list has the handle word k + 1; 0 is the null function. The kernel's table parameter is a buffer of 64-bit words, one per slot, and each lookup dispatches on the word it
// reads there. So a table is a plain shared buffer, -setFunction:atIndex: stores a word into it, and binding it is a -setBuffer:. The table can change between dispatches without
// building another pipeline.
//
// Included from compute.m after the pipeline state, function and buffer classes.

@interface RedNaviMTLFunctionHandle : NSObject {
@public
    id<MTLDevice> dev_;
    NSString *name_;
    MTLFunctionType type_;
    uint64_t word_;                      // the pipeline's number for the function (position in its linked functions + 1)
    id pipeline_;                        // the pipeline it was made for (a handle only works with tables used with that pipeline)
}
@end

@implementation RedNaviMTLFunctionHandle
+ (void)load { Protocol *p = objc_getProtocol("MTLFunctionHandle"); if (p) class_addProtocol(self, p); }
- (MTLFunctionType)functionType { return type_; }
- (NSString *)name { return name_; }
- (id<MTLDevice>)device { return dev_; }
@end

@interface RedNaviMTLVisibleFunctionTable : NSObject {
@public
    id<MTLDevice> dev_;
    RedNaviMTLBuffer *buf_;              // one 64-bit word per slot
    NSUInteger count_;
}
@end

@implementation RedNaviMTLVisibleFunctionTable
+ (void)load { Protocol *p = objc_getProtocol("MTLVisibleFunctionTable"); if (p) class_addProtocol(self, p); }
+ (void)initialize { if (self == [RedNaviMTLVisibleFunctionTable class]) rn_add_default_resolver(self); }
- (void)setFunction:(id)function atIndex:(NSUInteger)index {
    if (index >= count_) return;
    uint64_t word = 0;                   // nil clears the slot: a call of it does nothing and returns zero
    if ([function isKindOfClass:[RedNaviMTLFunctionHandle class]]) word = ((RedNaviMTLFunctionHandle *)function)->word_;
    else if (function) rn_log("visible function table: a handle that is not from this plug-in is stored as the null function");
    uint64_t *w = buf_.contents;
    if (w) w[index] = word;
}
- (void)setFunctions:(const id __unsafe_unretained [])functions withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; i++) [self setFunction:(functions ? functions[i] : nil) atIndex:range.location + i];
}
- (MTLResourceID)gpuResourceID { MTLResourceID r = {0}; return r; }
- (id<MTLDevice>)device { return dev_; }
- (NSString *)label { return buf_.label; }
- (void)setLabel:(NSString *)l { buf_.label = l; }
- (MTLCPUCacheMode)cpuCacheMode { return MTLCPUCacheModeDefaultCache; }
- (MTLStorageMode)storageMode { return MTLStorageModeShared; }
- (MTLHazardTrackingMode)hazardTrackingMode { return MTLHazardTrackingModeDefault; }
- (MTLResourceOptions)resourceOptions { return MTLResourceStorageModeShared; }
- (id<MTLHeap>)heap { return nil; }
- (NSUInteger)heapOffset { return 0; }
- (NSUInteger)allocatedSize { return buf_.length; }
- (MTLPurgeableState)setPurgeableState:(MTLPurgeableState)state { (void)state; return MTLPurgeableStateNonVolatile; }
- (void)makeAliasable { [buf_ makeAliasable]; }
- (BOOL)isAliasable { return [buf_ isAliasable]; }
- (kern_return_t)setOwnerWithIdentity:(task_id_token_t)token { (void)token; return 0; }
@end

@interface RedNaviMTLComputePipelineState (RedNaviFunctionTable)
- (id)functionHandleWithFunction:(id)function;
- (id)newVisibleFunctionTableWithDescriptor:(id)descriptor;
@end

@implementation RedNaviMTLComputePipelineState (RedNaviFunctionTable)
- (id)functionHandleWithFunction:(id)function {
    RedNaviMTLFunction *f = [function isKindOfClass:[RedNaviMTLFunction class]] ? function : rn_source_function(function, dev);       // the app holds the function of a source library as the system made it
    RedNaviMTLFunction *k = [src isKindOfClass:[RedNaviMTLFunction class]] ? src : nil;
    if (!f || !k) return nil;
    NSArray *linked = k->linkedFns;
    for (NSUInteger i = 0; i < linked.count; i++) {
        RedNaviMTLFunction *cand = linked[i];
        // the app can hold another object for the same function of the library: the symbol and the bitcode say it is the same
        if (cand != f && !([cand->name isEqualToString:f->name] && [cand->bitcode isEqualToData:f->bitcode])) continue;
        RedNaviMTLFunctionHandle *h = [RedNaviMTLFunctionHandle new];
        h->dev_ = dev; h->name_ = f.name; h->type_ = f->type; h->word_ = i + 1; h->pipeline_ = self;
        return h;
    }
    rn_log("functionHandleWithFunction: %s is not one of the %lu functions linked into %s", f->name.UTF8String, (unsigned long)linked.count, fname.UTF8String);
    return nil;
}
- (id)newVisibleFunctionTableWithDescriptor:(id)descriptor {
    const NSUInteger n = [descriptor respondsToSelector:@selector(functionCount)] ? [(MTLVisibleFunctionTableDescriptor *)descriptor functionCount] : 0;
    if (!n || n > (1u << 20)) return nil;
    RedNaviMTLVisibleFunctionTable *t = [RedNaviMTLVisibleFunctionTable new];
    t->dev_ = dev; t->count_ = n;
    t->buf_ = [[RedNaviMTLBuffer alloc] initWithDevice:dev length:MAX(n * 8, (NSUInteger)16) options:MTLResourceStorageModeShared];
    if (!t->buf_) return nil;
    memset(t->buf_.contents, 0, t->buf_.length);
    return t;
}
@end

@interface RedNaviMTLComputeCommandEncoder (RedNaviFunctionTable)
- (void)setVisibleFunctionTable:(id)table atBufferIndex:(NSUInteger)index;
- (void)setVisibleFunctionTables:(const id __unsafe_unretained [])tables withBufferRange:(NSRange)range;
@end

@implementation RedNaviMTLComputeCommandEncoder (RedNaviFunctionTable)
- (void)setVisibleFunctionTable:(id)table atBufferIndex:(NSUInteger)index {
    if (![table isKindOfClass:[RedNaviMTLVisibleFunctionTable class]]) return;
    [self setBuffer:(id<MTLBuffer>)((RedNaviMTLVisibleFunctionTable *)table)->buf_ offset:0 atIndex:index];
}
- (void)setVisibleFunctionTables:(const id __unsafe_unretained [])tables withBufferRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; i++) [self setVisibleFunctionTable:(tables ? tables[i] : nil) atBufferIndex:range.location + i];
}
@end
