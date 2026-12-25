// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Helemen7
//
// Several textures over one IOSurface: what is written through one must be seen through the others in the same command buffer and in the next one. Every line must say ok, as on Apple's drivers.
// xcrun metal -std=metal3.0 -mmacosx-version-min=13.0 -o surf.metallib tools/surface_siblings_test.metal
// clang -fobjc-arc -framework Metal -framework IOSurface -framework Foundation -framework CoreGraphics tools/surface_siblings_test.m -o surface_siblings_test && ./surface_siblings_test surf.metallib
#import <Metal/Metal.h>
#import <IOSurface/IOSurface.h>
#define N 256
static id<MTLDevice> dev; static id<MTLCommandQueue> q; static id<MTLComputePipelineState> pf, pr;
static const uint32_t OLD = 0x11111111, NEW = 0xffff0000;   // BGRA8 as uint: opaque red
static void fill(IOSurfaceRef s, uint32_t v) { IOSurfaceLock(s, 0, NULL); uint8_t *p = IOSurfaceGetBaseAddress(s); size_t r = IOSurfaceGetBytesPerRow(s); for (int y = 0; y < N; y++) for (int x = 0; x < N; x++) *(uint32_t *)(p + y * r + 4 * x) = v; IOSurfaceUnlock(s, 0, NULL); }
static void count(const uint8_t *p, size_t r, int x0, int x1, uint32_t want, int *bad) { for (int y = 0; y < N; y++) for (int x = x0; x < x1; x++) if (*(const uint32_t *)(p + y * r + 4 * x) != want) (*bad)++; }
static void wr(id<MTLCommandBuffer> cb, int w, id<MTLTexture> t, id<MTLTexture> src, id<MTLBuffer> sb, int x0, int x1) {
    if (w == 0 || w == 1) { id<MTLBlitCommandEncoder> e = [cb blitCommandEncoder];
        if (!w) [e copyFromBuffer:sb sourceOffset:0 sourceBytesPerRow:N * 4 sourceBytesPerImage:N * N * 4 sourceSize:MTLSizeMake(x1 - x0, N, 1) toTexture:t destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(x0, 0, 0)];
        else [e copyFromTexture:src sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(x0, 0, 0) sourceSize:MTLSizeMake(x1 - x0, N, 1) toTexture:t destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(x0, 0, 0)];
        [e endEncoding]; }
    else if (w == 2) { MTLRenderPassDescriptor *d = [MTLRenderPassDescriptor new]; d.colorAttachments[0].texture = t; d.colorAttachments[0].loadAction = MTLLoadActionClear; d.colorAttachments[0].storeAction = MTLStoreActionStore; d.colorAttachments[0].clearColor = MTLClearColorMake(1, 0, 0, 1); [[cb renderCommandEncoderWithDescriptor:d] endEncoding]; }
    else { id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder]; uint32_t r[4] = {x0, 0, x1, N}; float c[4] = {1, 0, 0, 1}; [e setComputePipelineState:pf]; [e setTexture:t atIndex:0]; [e setBytes:r length:16 atIndex:0]; [e setBytes:c length:16 atIndex:1]; [e dispatchThreads:MTLSizeMake(N, N, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)]; [e endEncoding]; }
}
static void rd(id<MTLCommandBuffer> cb, int r, id<MTLTexture> t, id<MTLBuffer> b) {
    if (!r) { id<MTLBlitCommandEncoder> e = [cb blitCommandEncoder]; [e copyFromTexture:t sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(N, N, 1) toBuffer:b destinationOffset:0 destinationBytesPerRow:N * 4 destinationBytesPerImage:N * N * 4]; [e endEncoding]; }
    else { id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder]; [e setComputePipelineState:pr]; [e setTexture:t atIndex:0]; [e setBuffer:b offset:0 atIndex:0]; [e dispatchThreads:MTLSizeMake(N, N, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)]; [e endEncoding]; }
}
int main(int c, char **v) { @autoreleasepool {
    for (id<MTLDevice> d in MTLCopyAllDevices()) { printf("device %s\n", d.name.UTF8String); if (!dev) dev = d; }
    NSError *e = nil; id<MTLLibrary> l = [dev newLibraryWithURL:[NSURL fileURLWithPath:@(v[1])] error:&e]; if (!l) { NSLog(@"%@", e); return 1; }
    pf = [dev newComputePipelineStateWithFunction:[l newFunctionWithName:@"fillc"] error:&e]; pr = [dev newComputePipelineStateWithFunction:[l newFunctionWithName:@"readc"] error:&e]; if (!pf || !pr) { NSLog(@"%@", e); return 1; }
    q = [dev newCommandQueue];
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:N height:N mipmapped:NO]; td.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite | MTLTextureUsageRenderTarget;
    id<MTLTexture> src = [dev newTextureWithDescriptor:td]; id<MTLBuffer> sb = [dev newBufferWithLength:N * N * 4 options:0], out = [dev newBufferWithLength:N * N * 4 options:0];
    for (int i = 0; i < N * N; i++) ((uint32_t *)sb.contents)[i] = NEW;
    [src replaceRegion:MTLRegionMake2D(0, 0, N, N) mipmapLevel:0 withBytes:sb.contents bytesPerRow:N * 4];
    const char *wn[] = {"blit buffer", "blit texture", "render clear", "compute"}, *rn[] = {"blit", "compute"}; int total = 0;
    for (int mode = 0; mode < 3; mode++) for (int w = 0; w < 4; w++) for (int r = 0; r < 2; r++) {
        if (mode == 2 && (r || w == 2)) continue;
        IOSurfaceRef s = IOSurfaceCreate((__bridge CFDictionaryRef)@{(id)kIOSurfaceWidth: @N, (id)kIOSurfaceHeight: @N, (id)kIOSurfaceBytesPerElement: @4, (id)kIOSurfacePixelFormat: @((uint32_t)'BGRA')}); fill(s, OLD);
        id<MTLTexture> a = [dev newTextureWithDescriptor:td iosurface:s plane:0], b = [dev newTextureWithDescriptor:td iosurface:s plane:0];
        memset(out.contents, 0x55, N * N * 4); int bad = 0, sbad = 0;
        id<MTLCommandBuffer> cb = [q commandBuffer];
        if (mode == 2) { wr(cb, w, a, src, sb, 0, N / 2); wr(cb, w, b, src, sb, N / 2, N); }        // each texture writes its half
        else { wr(cb, w, a, src, sb, 0, N); if (mode == 1) { [cb commit]; cb = [q commandBuffer]; } rd(cb, r, b, out); }
        [cb commit]; [cb waitUntilCompleted];
        if (mode < 2) count(out.contents, N * 4, 0, N, NEW, &bad);
        IOSurfaceLock(s, 1, NULL); count(IOSurfaceGetBaseAddress(s), IOSurfaceGetBytesPerRow(s), 0, N, NEW, &sbad); IOSurfaceUnlock(s, 1, NULL);
        printf("%-28s write %-13s read %-8s: read wrong %5d, surface wrong %5d  %s%s\n", mode == 0 ? "same command buffer" : mode == 1 ? "next command buffer" : "two halves, two textures", wn[w], mode == 2 ? "-" : rn[r], bad, sbad, bad || sbad ? "FAIL" : "ok", cb.error ? " ERROR" : ""); total += bad || sbad; CFRelease(s); }
    for (int w = 0; w < 4; w++) for (int r = 0; r < 2; r++) for (int ev = 0; ev < 2; ev++) {   // ping-pong: A left, B right, A read, B left old, A read, then both in the next command buffer
        if (w == 2) continue;
        IOSurfaceRef s = IOSurfaceCreate((__bridge CFDictionaryRef)@{(id)kIOSurfaceWidth: @N, (id)kIOSurfaceHeight: @N, (id)kIOSurfaceBytesPerElement: @4, (id)kIOSurfacePixelFormat: @((uint32_t)'BGRA')}); fill(s, OLD);
        id<MTLTexture> t[3]; for (int i = 0; i < 3; i++) t[i] = [dev newTextureWithDescriptor:td iosurface:s plane:0];
        id<MTLBuffer> o[5]; for (int i = 0; i < 5; i++) o[i] = [dev newBufferWithLength:N * N * 4 options:0];
        id<MTLSharedEvent> e = [dev newSharedEvent]; int bad = 0, sbad = 0;
        id<MTLCommandBuffer> cb = [q commandBuffer];
        wr(cb, w, t[0], src, sb, 0, N / 2); if (ev) [cb encodeSignalEvent:e value:1]; rd(cb, r, t[1], o[0]); wr(cb, w, t[1], src, sb, N / 2, N); rd(cb, r, t[0], o[1]); rd(cb, r, t[2], o[2]); [cb commit];
        cb = [q commandBuffer]; rd(cb, r, t[0], o[3]); rd(cb, r, t[1], o[4]); [cb commit]; [cb waitUntilCompleted];
        count(o[0].contents, N * 4, 0, N / 2, NEW, &bad); count(o[0].contents, N * 4, N / 2, N, OLD, &bad);
        for (int i = 1; i < 5; i++) count(o[i].contents, N * 4, 0, N, NEW, &bad);
        IOSurfaceLock(s, 1, NULL); count(IOSurfaceGetBaseAddress(s), IOSurfaceGetBytesPerRow(s), 0, N, NEW, &sbad); IOSurfaceUnlock(s, 1, NULL);
        printf("three textures%-14s write %-13s read %-8s: read wrong %5d, surface wrong %5d  %s\n", ev ? ", event" : "", wn[w], rn[r], bad, sbad, bad || sbad ? "FAIL" : "ok"); total += bad || sbad; CFRelease(s); }
    printf("%d failed\n", total); return total; } }
