// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors
//
// Decodes the first N frames of a movie through a public VTDecompressionSession and reports the speed, the CPU time spent and the output pixel format. With the
// RedNaviVideo VideoToolbox bridge armed (RN_VT_BRIDGE=1 or /Users/Shared/rednavi-video) the frames come from the VCN; otherwise from Apple's software decoder.
// Build: clang -fobjc-arc -framework Foundation -framework AVFoundation -framework CoreMedia -framework CoreVideo -framework VideoToolbox -framework Metal tools/rn_vt_decode_test.m -o rn_vt_decode_test
// Run:   RN_VT_BRIDGE=1 RN_DIAG=1 ./rn_vt_decode_test movie.mov [frames]
//        RN_VT_REGISTER=RedNaviVTDecoder.bundle/Contents/MacOS/RedNaviVTDecoder RN_REQUIRE_HW=1 ./rn_vt_decode_test movie.mov   (the registered VideoToolbox decoder)
#import <AVFoundation/AVFoundation.h>
#import <Metal/Metal.h>
#import <VideoToolbox/VideoToolbox.h>
#include <stdatomic.h>
#include <sys/resource.h>
#include <dlfcn.h>

extern OSStatus VTRegisterVideoDecoder(FourCharCode, void *);
extern OSStatus VTRegisterVideoDecoderWithInfo(FourCharCode, CFDictionaryRef, void *);

static atomic_int g_out, g_err;
static OSType g_fmt;
static size_t g_w, g_h;

static void cb(void *ref, void *src, OSStatus st, VTDecodeInfoFlags f, CVImageBufferRef img, CMTime pts, CMTime dur) {
    (void)ref; (void)src; (void)f; (void)pts; (void)dur;
    if (st || !img) { atomic_fetch_add(&g_err, 1); return; }
    if (!g_fmt) { IOSurfaceRef io = CVPixelBufferGetIOSurface(img); fprintf(stderr, "surface %p planes %zu bpr %zu/%zu h %zu/%zu alloc %zu\n", io, io ? IOSurfaceGetPlaneCount(io) : 0, io ? IOSurfaceGetBytesPerRowOfPlane(io, 0) : 0, io ? IOSurfaceGetBytesPerRowOfPlane(io, 1) : 0, io ? IOSurfaceGetHeightOfPlane(io, 0) : 0, io ? IOSurfaceGetHeightOfPlane(io, 1) : 0, io ? IOSurfaceGetAllocSize(io) : 0); if (io) { IOSurfaceLock(io, kIOSurfaceLockReadOnly, NULL); fprintf(stderr, "base %% 4096 = %lu, plane 0 %% 4096 = %lu, plane 1 %% 4096 = %lu, plane 1 starts %lu bytes after the base\n", (unsigned long)((uintptr_t)IOSurfaceGetBaseAddress(io) & 4095), (unsigned long)((uintptr_t)IOSurfaceGetBaseAddressOfPlane(io, 0) & 4095), (unsigned long)((uintptr_t)IOSurfaceGetBaseAddressOfPlane(io, 1) & 4095), (unsigned long)((uint8_t *)IOSurfaceGetBaseAddressOfPlane(io, 1) - (uint8_t *)IOSurfaceGetBaseAddress(io))); IOSurfaceUnlock(io, kIOSurfaceLockReadOnly, NULL); } }
    g_fmt = CVPixelBufferGetPixelFormatType(img); g_w = CVPixelBufferGetWidth(img); g_h = CVPixelBufferGetHeight(img);
    atomic_fetch_add(&g_out, 1);
}

static double cpu_s(void) { struct rusage u; getrusage(RUSAGE_SELF, &u); return u.ru_utime.tv_sec + u.ru_stime.tv_sec + (u.ru_utime.tv_usec + u.ru_stime.tv_usec) / 1e6; }

int main(int argc, char **argv) {
    @autoreleasepool {
        if (argc < 2) { fprintf(stderr, "usage: %s movie [frames]\n", argv[0]); return 2; }
        const int want = argc > 2 ? atoi(argv[2]) : 240;
        if (getenv("RN_VT_REGISTER")) {                           // register RedNaviVTDecoder.bundle's factory in this process
            void *h = dlopen(getenv("RN_VT_REGISTER"), RTLD_NOW);
            void *f = h ? dlsym(h, "RedNaviVTDecoder_CreateInstance") : NULL;
            fprintf(stderr, "register: %p %d %d %d %d\n", f, f ? (int)VTRegisterVideoDecoderWithInfo('hvc1', (__bridge CFDictionaryRef)@{@"VTCodecType": @"hvc1", @"VTIsHardwareAccelerated": @YES}, f) : -1, f ? (int)VTRegisterVideoDecoder('avc1', f) : -1,
                    f ? (int)VTRegisterVideoDecoderWithInfo('av01', (__bridge CFDictionaryRef)@{@"VTCodecType": @"av01", @"VTIsHardwareAccelerated": @YES}, f) : -1,
                    f ? (int)VTRegisterVideoDecoderWithInfo('vp09', (__bridge CFDictionaryRef)@{@"VTCodecType": @"vp09", @"VTIsHardwareAccelerated": @YES}, f) : -1);
        }
        (void)MTLCreateSystemDefaultDevice();                     // loads the Metal plug-in, which arms the bridge
        AVURLAsset *asset = [AVURLAsset assetWithURL:[NSURL fileURLWithPath:@(argv[1])]];
        AVAssetTrack *track = [asset tracksWithMediaType:AVMediaTypeVideo].firstObject;
        if (!track) { fprintf(stderr, "no video track\n"); return 1; }
        NSError *e = nil;
        AVAssetReader *rd = [AVAssetReader assetReaderWithAsset:asset error:&e];
        AVAssetReaderTrackOutput *out = [AVAssetReaderTrackOutput assetReaderTrackOutputWithTrack:track outputSettings:nil];   // compressed samples
        [rd addOutput:out];
        [rd startReading];
        CMFormatDescriptionRef fd = (__bridge CMFormatDescriptionRef)track.formatDescriptions.firstObject;
        VTDecompressionOutputCallbackRecord rec = {cb, NULL};
        VTDecompressionSessionRef s = NULL;
        OSStatus st = VTDecompressionSessionCreate(NULL, fd, getenv("RN_REQUIRE_HW") ? (__bridge CFDictionaryRef)@{(__bridge NSString *)kVTVideoDecoderSpecification_RequireHardwareAcceleratedVideoDecoder: @YES} : NULL,
            getenv("RN_CA_COMPAT") ? (__bridge CFDictionaryRef)@{@"IOSurfaceCoreAnimationCompatibility": @YES} : NULL, &rec, &s);
        const FourCharCode codec = CMFormatDescriptionGetMediaSubType(fd);
        printf("VTDecompressionSessionCreate %d, hardware decode supported for %c%c%c%c: %d\n", (int)st, (char)(codec >> 24), (char)(codec >> 16), (char)(codec >> 8), (char)codec,
               VTIsHardwareDecodeSupported(codec));
        if (st) return 1;
        CFBooleanRef hw = NULL;
        VTSessionCopyProperty(s, kVTDecompressionPropertyKey_UsingHardwareAcceleratedVideoDecoder, NULL, &hw);
        printf("session reports hardware decoder: %s\n", hw == kCFBooleanTrue ? "yes" : hw ? "no" : "unknown");
        const double c0 = cpu_s(), t0 = CFAbsoluteTimeGetCurrent();
        int sent = 0;
        while (sent < want) {
            CMSampleBufferRef sb = [out copyNextSampleBuffer];
            if (!sb) break;
            if (CMSampleBufferGetNumSamples(sb) > 0) {
                st = VTDecompressionSessionDecodeFrame(s, sb, kVTDecodeFrame_EnableAsynchronousDecompression | (getenv("RN_TEMPORAL") ? kVTDecodeFrame_EnableTemporalProcessing : 0), NULL, NULL);
                if (st) atomic_fetch_add(&g_err, 1);
                sent++;
            }
            CFRelease(sb);
        }
        VTDecompressionSessionFinishDelayedFrames(s);
        VTDecompressionSessionWaitForAsynchronousFrames(s);
        const double t = CFAbsoluteTimeGetCurrent() - t0, c = cpu_s() - c0;
        printf("%d sent, %d frames out, %d errors, %.2f s, %.0f fps, CPU %.2f s (%.0f%% of one core), output %c%c%c%c %zux%zu\n", sent, atomic_load(&g_out), atomic_load(&g_err), t,
               atomic_load(&g_out) / t, c, 100 * c / t, (char)(g_fmt >> 24), (char)(g_fmt >> 16), (char)(g_fmt >> 8), (char)g_fmt, g_w, g_h);
        VTDecompressionSessionInvalidate(s);
        CFRelease(s);
    }
    return 0;
}
