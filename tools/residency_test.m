// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors
//
// Metal 3 residency sets on the default device: create, add buffers/textures/heaps, commit, count, remove, attach to a queue, and run a kernel with the queue's set resident.
// Build: clang -fobjc-arc -framework Metal -framework Foundation tools/residency_test.m -o residency_test
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

static int fails;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL %s: ", #c); printf(__VA_ARGS__); printf("\n"); fails++; } else printf("ok   %s\n", #c); } while (0)

int main(void) {
    @autoreleasepool {
        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        printf("device %s\n", dev.name.UTF8String);
        if (@available(macOS 15.0, *)) {
            MTLResidencySetDescriptor *d = [MTLResidencySetDescriptor new];
            d.label = @"test"; d.initialCapacity = 4;
            NSError *err = nil;
            id<MTLResidencySet> set = [dev newResidencySetWithDescriptor:d error:&err];
            CHECK(set != nil, "%s", err.description.UTF8String);
            if (!set) return 1;
            CHECK([set.label isEqualToString:@"test"], "label");
            CHECK(set.device == dev, "device");
            id<MTLBuffer> b1 = [dev newBufferWithLength:4096 options:MTLResourceStorageModeShared];
            id<MTLBuffer> b2 = [dev newBufferWithLength:8192 options:MTLResourceStorageModeShared];
            MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:64 height:64 mipmapped:NO];
            id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
            MTLHeapDescriptor *hd = [MTLHeapDescriptor new]; hd.size = 1 << 20; hd.storageMode = MTLStorageModeShared;
            id<MTLHeap> heap = [dev newHeapWithDescriptor:hd];
            [set addAllocation:b1];
            id<MTLAllocation> more[] = {b2, tex, heap};
            [set addAllocations:more count:3];
            [set addAllocation:b1];                                   // twice: still one
            CHECK(set.allocationCount == 4, "count %lu", (unsigned long)set.allocationCount);
            CHECK([set containsAllocation:b2], "contains");
            CHECK(set.allocatedSize == 0, "size before commit %llu", set.allocatedSize);
            [set commit];
            CHECK(set.allocatedSize >= 4096 + 8192, "size after commit %llu", set.allocatedSize);
            [set removeAllocation:b2];
            CHECK(![set containsAllocation:b2] && set.allAllocations.count == 3, "remove");
            [set requestResidency];
            id<MTLCommandQueue> q = [dev newCommandQueue];
            [q addResidencySet:set];
            id<MTLCommandBuffer> cb = [q commandBuffer];
            id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
            [bl fillBuffer:b1 range:NSMakeRange(0, 4096) value:0x5a];
            [bl endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            CHECK(cb.status == MTLCommandBufferStatusCompleted && ((uint8_t *)b1.contents)[100] == 0x5a, "command with the set attached");
            [q removeResidencySet:set];
            [set endResidency];
            [set removeAllAllocations];
            CHECK(set.allocationCount == 0, "empty");
        } else printf("macOS 15 needed\n");
        printf(fails ? "%d FAILED\n" : "all ok\n", fails);
        return fails != 0;
    }
}
