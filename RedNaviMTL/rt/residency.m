// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Helemen7

// MTLResidencySet (macOS 15). The memory of a buffer, texture or heap stays bound from its creation to its end, so there is no residency to manage: a set keeps the
// bookkeeping Metal promises (changes pending until commit, the size at the last commit) and holds its allocations. Residency sets give no hazard tracking in Metal
// either: that stays with useResource and useHeap.
// A texture over an IOSurface is the exception: the shader reads a private copy of it (surface.m), which the surface's new contents reach only for a command buffer that names the
// texture. A shader that gets at it through an argument buffer names it by the set alone, so a command buffer names those of its own sets and of its queue's when it is committed. As read:
// what a shader writes to one goes back to the surface only with useResource:usage: and its write flag.
#import "rt.h"
#import <objc/runtime.h>
#include <stdatomic.h>

API_AVAILABLE(macos(15.0))
@interface RedNaviMTLResidencySet : NSObject <MTLResidencySet> {
    id<MTLDevice> dev;
    NSString *name;
    NSMutableOrderedSet<id<MTLAllocation>> *allocations;
    uint64_t committed;
    NSArray<RedNaviMTLTexture *> *overSurfaces;      // as of the last commit
}
- (NSArray<RedNaviMTLTexture *> *)overSurfaces;
@end
static _Atomic bool rn_any_over_surfaces;      // a set with one was committed: until then a command buffer's commit asks nothing here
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
        NSMutableArray *over = nil;
        for (id<MTLAllocation> a in allocations) {
            committed += a.allocatedSize;
            if ([a isKindOfClass:[RedNaviMTLTexture class]] && ((RedNaviMTLTexture *)a)->surf) [over ?: (over = [NSMutableArray new]) addObject:a];
        }
        overSurfaces = over;
        if (over) atomic_store(&rn_any_over_surfaces, true);
    }
}
- (NSArray<RedNaviMTLTexture *> *)overSurfaces { @synchronized (self) { return overSurfaces; } }
- (void)requestResidency {}
- (void)endResidency {}
@end

// A queue and a command buffer keep their sets, and with them the allocations, for as long as they live.
static char rn_sets_key;
static void rn_hold(id owner, id set, BOOL add) {
    @synchronized (owner) {
        NSMutableArray *held = objc_getAssociatedObject(owner, &rn_sets_key);
        if (!held) objc_setAssociatedObject(owner, &rn_sets_key, held = [NSMutableArray new], OBJC_ASSOCIATION_RETAIN_NONATOMIC);
        if (!set) return;
        if (add) [held addObject:set];
        else [held removeObjectIdenticalTo:set];
    }
}
void rn_residency_use(RedNaviMTLCommandBuffer *cb) {
    if (!atomic_load(&rn_any_over_surfaces)) return;
    if (@available(macOS 15.0, *)) {
        for (id owner in @[cb, cb.commandQueue]) {
            NSArray<RedNaviMTLResidencySet *> *sets;
            @synchronized (owner) { sets = [objc_getAssociatedObject(owner, &rn_sets_key) copy]; }
            for (RedNaviMTLResidencySet *s in sets) for (RedNaviMTLTexture *t in s.overSurfaces) [cb use:t write:NO];
        }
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
