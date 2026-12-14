// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors
//
// Metal 3 residency sets (MTLResidencySet, macOS 15). Everything this plug-in allocates is bound for its whole life (RADV keeps the memory of a buffer, texture or heap bound
// from creation to destruction), so there is no residency to manage: a set only has to keep the bookkeeping the API promises (pending changes until commit, the committed list, the
// size at the last commit, the objects it holds alive) and to be accepted by the queue and by the command buffers. The design follows the residency set work of darrenintr's
// fork (credited in the README), written again for this plug-in's classes.
//
// Included from compute.m after the heap class, because the allocations it accepts are this plug-in's buffers, textures and heaps.

@interface RedNaviMTLResidencySet : NSObject {
@public
    id<MTLDevice> dev_;
    NSString *label_;
    NSMutableOrderedSet *pending_;        // what the set holds now, committed or not
    NSArray *committed_;                  // what the last commit saw
    uint64_t committedBytes_;
    BOOL resident_;
}
- (instancetype)initWithDevice:(id<MTLDevice>)d label:(NSString *)label capacity:(NSUInteger)capacity;
@end

static BOOL rn_allocation_ok(id a) {
    return [a isKindOfClass:[RedNaviMTLBuffer class]] || [a isKindOfClass:[RedNaviMTLTexture class]] || [a isKindOfClass:[RedNaviMTLHeap class]];
}
static void rn_require(BOOL ok, NSString *what) { if (!ok) [NSException raise:NSInvalidArgumentException format:@"%@", what]; }

@implementation RedNaviMTLResidencySet
+ (void)load { Protocol *p = objc_getProtocol("MTLResidencySet"); if (p) class_addProtocol(self, p); }
- (instancetype)initWithDevice:(id<MTLDevice>)d label:(NSString *)label capacity:(NSUInteger)capacity {
    if (!(self = [super init])) return nil;
    dev_ = d; label_ = [label copy];
    pending_ = [NSMutableOrderedSet orderedSetWithCapacity:MIN(capacity, (NSUInteger)65536)];
    committed_ = @[];
    return self;
}
- (id<MTLDevice>)device { return dev_; }
- (NSString *)label { return label_; }
- (uint64_t)allocatedSize { @synchronized (self) { return committedBytes_; } }
- (NSArray *)allAllocations { @synchronized (self) { return pending_.array; } }
- (NSUInteger)allocationCount { @synchronized (self) { return pending_.count; } }
- (BOOL)containsAllocation:(id)a { if (!a) return NO; @synchronized (self) { return [pending_ containsObject:a]; } }
- (void)addAllocation:(id)a {
    rn_require(a != nil, @"allocation is nil");
    rn_require(rn_allocation_ok(a), @"allocation was not created by this device");
    @synchronized (self) { [pending_ addObject:a]; }
}
- (void)addAllocations:(const id __unsafe_unretained [])list count:(NSUInteger)n {
    for (NSUInteger i = 0; i < n; i++) [self addAllocation:list[i]];
}
- (void)removeAllocation:(id)a { if (a) @synchronized (self) { [pending_ removeObject:a]; } }
- (void)removeAllocations:(const id __unsafe_unretained [])list count:(NSUInteger)n {
    for (NSUInteger i = 0; i < n; i++) [self removeAllocation:list[i]];
}
- (void)removeAllAllocations { @synchronized (self) { [pending_ removeAllObjects]; } }
- (void)commit {
    @synchronized (self) {
        committed_ = pending_.array;
        uint64_t bytes = 0;
        for (id a in committed_) {                      // a resource that lives in a heap of the set is counted with the heap
            if (![a isKindOfClass:[RedNaviMTLHeap class]] && [a respondsToSelector:@selector(heap)]) {
                id h = [(id<MTLResource>)a heap];
                if (h && [pending_ containsObject:h]) continue;
            }
            const uint64_t n = [(id<MTLAllocation>)a allocatedSize];
            bytes = n > UINT64_MAX - bytes ? UINT64_MAX : bytes + n;
        }
        committedBytes_ = bytes;
    }
}
- (void)requestResidency { @synchronized (self) { resident_ = YES; } }
- (void)endResidency { @synchronized (self) { resident_ = NO; } }
@end
