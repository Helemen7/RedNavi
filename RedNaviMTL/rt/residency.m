// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Helemen7

// MTLResidencySet (macOS 15). The memory of a buffer, texture or heap stays bound from its creation to its end, so there is no residency to manage: a set keeps the
// bookkeeping Metal promises (changes pending until commit, the size at the last commit) and holds its allocations. Residency sets give no hazard tracking in Metal
// either: that stays with useResource and useHeap.
#import "rt.h"
#import <objc/runtime.h>

API_AVAILABLE(macos(15.0))
@interface RedNaviMTLResidencySet : NSObject <MTLResidencySet> {
    id<MTLDevice> dev;
    NSString *name;
    NSMutableOrderedSet<id<MTLAllocation>> *allocations;
    uint64_t committed;
}
@end
@implementation RedNaviMTLResidencySet
- (instancetype)initWithDevice:(id<MTLDevice>)d descriptor:(MTLResidencySetDescriptor *)x {
    if (!(self = [super init])) return nil;
    dev = d; name = [x.label copy];
    allocations = [[NSMutableOrderedSet alloc] initWithCapacity:x.initialCapacity];
    return self;
}
- (id<MTLDevice>)device { return dev; }
- (NSString *)label { return name; }
- (uint64_t)allocatedSize { @synchronized (self) { return committed; } }
- (NSUInteger)allocationCount { @synchronized (self) { return allocations.count; } }
- (NSArray<id<MTLAllocation>> *)allAllocations { @synchronized (self) { return [allocations.array copy]; } }
- (BOOL)containsAllocation:(id<MTLAllocation>)a { @synchronized (self) { return a && [allocations containsObject:a]; } }
- (void)addAllocation:(id<MTLAllocation>)a { @synchronized (self) { if (a) [allocations addObject:a]; } }
- (void)addAllocations:(const id<MTLAllocation> __unsafe_unretained [])a count:(NSUInteger)n { for (NSUInteger i = 0; i < n; i++) [self addAllocation:a[i]]; }
- (void)removeAllocation:(id<MTLAllocation>)a { @synchronized (self) { if (a) [allocations removeObject:a]; } }
- (void)removeAllocations:(const id<MTLAllocation> __unsafe_unretained [])a count:(NSUInteger)n { for (NSUInteger i = 0; i < n; i++) [self removeAllocation:a[i]]; }
- (void)removeAllAllocations { @synchronized (self) { [allocations removeAllObjects]; } }
- (void)commit {
    @synchronized (self) {
        committed = 0;
        for (id<MTLAllocation> a in allocations) committed += a.allocatedSize;
    }
}
- (void)requestResidency {}
- (void)endResidency {}
@end

// A queue and a command buffer keep their sets, and with them the allocations, for as long as they live.
static void rn_hold(id owner, id set, BOOL add) {
    static char key;
    @synchronized (owner) {
        NSMutableArray *held = objc_getAssociatedObject(owner, &key);
        if (!held) objc_setAssociatedObject(owner, &key, held = [NSMutableArray new], OBJC_ASSOCIATION_RETAIN_NONATOMIC);
        if (!set) return;
        if (add) [held addObject:set];
        else [held removeObjectIdenticalTo:set];
    }
}
@implementation RedNaviMTLCommandQueue (RNResidency)
- (void)addResidencySet:(id)s { rn_hold(self, s, YES); }
- (void)addResidencySets:(const id __unsafe_unretained [])s count:(NSUInteger)n { for (NSUInteger i = 0; i < n; i++) rn_hold(self, s[i], YES); }
- (void)removeResidencySet:(id)s { rn_hold(self, s, NO); }
- (void)removeResidencySets:(const id __unsafe_unretained [])s count:(NSUInteger)n { for (NSUInteger i = 0; i < n; i++) rn_hold(self, s[i], NO); }
@end
@implementation RedNaviMTLCommandBuffer (RNResidency)
- (void)useResidencySet:(id)s { rn_hold(self, s, YES); }
- (void)useResidencySets:(const id __unsafe_unretained [])s count:(NSUInteger)n { for (NSUInteger i = 0; i < n; i++) rn_hold(self, s[i], YES); }
@end

void rn_residency_install(Class k, Class sup) {
    if (@available(macOS 15.0, *)) {
        rn_make(k, sup, "newResidencySetWithDescriptor:error:", "@32@0:8@16^@24", ^uintptr_t(id self, MTLResidencySetDescriptor *x, NSError *__autoreleasing *error) {
            return GIVE([[RedNaviMTLResidencySet alloc] initWithDevice:self descriptor:x]);
        });
    }
}
