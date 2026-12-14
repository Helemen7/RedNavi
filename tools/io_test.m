// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors
//
// Metal I/O on the default device: a plain file and files compressed with each method of MTLIOCreateCompressionContext, loaded into a buffer, into memory and into a texture,
// with a completed handler, a status copied to a buffer and an event signalled after the loads.
// Build: clang -fobjc-arc -framework Metal -framework Foundation tools/io_test.m -o io_test
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

static int fails;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL %s\n", #c); fails++; } else printf("ok   %s\n", #c); } while (0)

int main(void) {
    @autoreleasepool {
        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        printf("device %s\n", dev.name.UTF8String);
        enum { N = 5000 };
        static uint8_t data[N];
        for (int i = 0; i < N; i++) data[i] = (uint8_t)((i / 7) ^ (i * 13 >> 5));
        NSString *dir = NSTemporaryDirectory();
        NSString *plain = [dir stringByAppendingPathComponent:@"rn_io_plain.bin"];
        [[NSData dataWithBytes:data length:N] writeToFile:plain atomically:YES];
        MTLIOCommandQueueDescriptor *qd = [MTLIOCommandQueueDescriptor new];
        NSError *err = nil;
        id<MTLIOCommandQueue> q = [dev newIOCommandQueueWithDescriptor:qd error:&err];
        CHECK(q != nil);
        if (!q) return 1;
        for (int method = -1; method <= 4; method++) {
            NSString *path = plain;
            if (method >= 0) {
                path = [dir stringByAppendingPathComponent:[NSString stringWithFormat:@"rn_io_c%d.bin", method]];
                void *ctx = MTLIOCreateCompressionContext(path.UTF8String, (MTLIOCompressionMethod)method, 1024);
                MTLIOCompressionContextAppendData(ctx, data, N);
                MTLIOFlushAndDestroyCompressionContext(ctx);
            }
            id<MTLIOFileHandle> f = method < 0 ? [dev newIOFileHandleWithURL:[NSURL fileURLWithPath:path] error:&err]
                                               : [dev newIOFileHandleWithURL:[NSURL fileURLWithPath:path] compressionMethod:(MTLIOCompressionMethod)method error:&err];
            printf("-- method %d\n", method);
            CHECK(f != nil);
            if (!f) continue;
            id<MTLBuffer> b = [dev newBufferWithLength:4096 options:MTLResourceStorageModeShared];
            id<MTLBuffer> st = [dev newBufferWithLength:16 options:MTLResourceStorageModeShared];
            uint8_t mem[600] = {0};
            MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR8Unorm width:32 height:8 mipmapped:NO];
            id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
            id<MTLSharedEvent> ev = [dev newSharedEvent];
            id<MTLIOCommandBuffer> cb = [q commandBuffer];
            __block int handled = 0;
            [cb addCompletedHandler:^(id<MTLIOCommandBuffer> c) { handled = (int)c.status; }];
            [cb loadBuffer:b offset:100 size:2000 sourceHandle:f sourceHandleOffset:1500];      // crosses chunk borders of the compressed files
            [cb loadBytes:mem size:600 sourceHandle:f sourceHandleOffset:4400];                 // reaches the short last chunk
            [cb loadTexture:tex slice:0 level:0 size:MTLSizeMake(32, 8, 1) sourceBytesPerRow:32 sourceBytesPerImage:256 destinationOrigin:MTLOriginMake(0, 0, 0) sourceHandle:f sourceHandleOffset:0];
            [cb copyStatusToBuffer:st offset:4];
            [cb signalEvent:ev value:7];
            [cb commit];
            [cb waitUntilCompleted];
            CHECK(cb.status == MTLIOStatusComplete);
            CHECK(handled == MTLIOStatusComplete);
            CHECK(memcmp((uint8_t *)b.contents + 100, data + 1500, 2000) == 0);
            CHECK(memcmp(mem, data + 4400, 600) == 0);
            uint8_t px[256]; [tex getBytes:px bytesPerRow:32 fromRegion:MTLRegionMake2D(0, 0, 32, 8) mipmapLevel:0];
            CHECK(memcmp(px, data, 256) == 0);
            CHECK(*(uint32_t *)((uint8_t *)st.contents + 4) == (uint32_t)MTLIOStatusComplete);
            CHECK(ev.signaledValue == 7);
        }
        NSError *e2 = nil;
        CHECK([dev newIOFileHandleWithURL:[NSURL fileURLWithPath:@"/nonexistent/x"] error:&e2] == nil && e2 != nil);
        printf(fails ? "%d FAILED\n" : "all ok\n", fails);
        return fails != 0;
    }
}
