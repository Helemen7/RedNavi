// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Mateusz Bierowiec and RedNavi contributors

// Test of the registered VideoToolbox encoder (RedNaviVideo/rn_vt_encoder.m) the way a WebRTC client uses it: a hardware session, low latency on request, pictures at a steady pace,
// a forced key frame, a change of the rate. Every stream is decoded in software and compared with its source.
//
// Without the card, on the software stand-in:   make vt-encode-test
// On the card, with a built plug-in, for this process only:
//     clang -arch x86_64 -O2 -fobjc-arc -framework Foundation -framework VideoToolbox -framework CoreMedia -framework CoreVideo tools/rn_vt_encode_test.m -o rn_vt_encode_test
//     RN_VT_ENCODE=1 RN_PLUGIN=build/Release/rt/RedNaviMTLDriver.bundle/Contents/MacOS/RedNaviMTLDriver ./rn_vt_encode_test h264 420v 1280 720 60
//
//     rn_vt_encode_test h264|hevc 420v|420f|BGRA WIDTH HEIGHT PICTURES [lowlatency] [pace] | life | narrow     exit 0 when all is well
#import <Foundation/Foundation.h>
#import <VideoToolbox/VideoToolbox.h>
#include <dlfcn.h>
#include <pthread.h>
#include <stdatomic.h>

static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
static NSMutableArray *samples;                                     // CMSampleBuffer or NSNumber (an error), in the order of the callbacks
static NSMutableArray<NSNumber *> *took;
static double t_in[100000];
static double now(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1e9; }

static void encoded(void *ref, void *frame, OSStatus st, VTEncodeInfoFlags fl, CMSampleBufferRef sb) {
    (void)ref; (void)fl;
    pthread_mutex_lock(&mu);
    [samples addObject:st || !sb ? (id)@(st) : (__bridge id)sb];
    [took addObject:@((now() - t_in[(intptr_t)frame - 1]) * 1e3)];
    pthread_mutex_unlock(&mu);
}

// Luma as a pattern that moves, chroma as slow ramps; in RGB the same idea.
static void draw(CVPixelBufferRef pb, int f) {
    CVPixelBufferLockBaseAddress(pb, 0);
    const int w = (int)CVPixelBufferGetWidth(pb), h = (int)CVPixelBufferGetHeight(pb);
    if (CVPixelBufferGetPixelFormatType(pb) == kCVPixelFormatType_32BGRA) {
        for (int y = 0; y < h; y++) {
            uint8_t *p = (uint8_t *)CVPixelBufferGetBaseAddress(pb) + y * CVPixelBufferGetBytesPerRow(pb);
            for (int x = 0; x < w; x++) { p[x * 4] = (uint8_t)(40 + (x + f * 4) / 8 % 160); p[x * 4 + 1] = (uint8_t)(40 + (y + f * 2) / 8 % 160); p[x * 4 + 2] = (uint8_t)(40 + (x + y) / 16 % 160); p[x * 4 + 3] = 255; }
        }
    } else {
        for (int y = 0; y < h; y++) {
            uint8_t *p = (uint8_t *)CVPixelBufferGetBaseAddressOfPlane(pb, 0) + y * CVPixelBufferGetBytesPerRowOfPlane(pb, 0);
            for (int x = 0; x < w; x++) p[x] = (uint8_t)(24 + ((x + f * 4) / 4 + y / 4) % 200);
        }
        for (int y = 0; y < h / 2; y++) {
            uint8_t *p = (uint8_t *)CVPixelBufferGetBaseAddressOfPlane(pb, 1) + y * CVPixelBufferGetBytesPerRowOfPlane(pb, 1);
            for (int x = 0; x < w / 2; x++) { p[x * 2] = (uint8_t)(64 + (x + f) / 8 % 128); p[x * 2 + 1] = (uint8_t)(64 + (y + f) / 8 % 128); }
        }
    }
    CVPixelBufferUnlockBaseAddress(pb, 0);
}

static CVPixelBufferRef make(OSType pf, int w, int h) {
    CVPixelBufferRef pb = NULL;
    CVPixelBufferCreate(NULL, (size_t)w, (size_t)h, pf, (__bridge CFDictionaryRef)@{(id)kCVPixelBufferIOSurfacePropertiesKey: @{}}, &pb);
    if (pf == kCVPixelFormatType_32BGRA) {
        CVBufferSetAttachment(pb, kCVImageBufferYCbCrMatrixKey, kCVImageBufferYCbCrMatrix_ITU_R_709_2, kCVAttachmentMode_ShouldPropagate);
    }
    return pb;
}

typedef struct { CVPixelBufferRef pb; OSStatus st; } decoded_t;
static void decoded(void *ref, void *f, OSStatus st, VTDecodeInfoFlags fl, CVImageBufferRef img, CMTime pts, CMTime dur) {
    (void)f; (void)fl; (void)pts; (void)dur;
    decoded_t *d = ref;
    d->st = st;
    if (d->pb) CVPixelBufferRelease(d->pb);
    d->pb = img ? CVPixelBufferRetain(img) : NULL;
}

static double psnr(CVPixelBufferRef a, CVPixelBufferRef b) {        // same format, all planes
    CVPixelBufferLockBaseAddress(a, 1); CVPixelBufferLockBaseAddress(b, 1);
    const size_t planes = CVPixelBufferGetPlaneCount(a);
    double sum = 0, n = 0;
    for (size_t p = 0; p < (planes ? planes : 1); p++) {
        const size_t w = planes ? CVPixelBufferGetWidthOfPlane(a, p) * (p ? 2 : 1) : CVPixelBufferGetWidth(a) * 4, h = planes ? CVPixelBufferGetHeightOfPlane(a, p) : CVPixelBufferGetHeight(a);
        const uint8_t *x = planes ? CVPixelBufferGetBaseAddressOfPlane(a, p) : CVPixelBufferGetBaseAddress(a), *y = planes ? CVPixelBufferGetBaseAddressOfPlane(b, p) : CVPixelBufferGetBaseAddress(b);
        const size_t sx = planes ? CVPixelBufferGetBytesPerRowOfPlane(a, p) : CVPixelBufferGetBytesPerRow(a), sy = planes ? CVPixelBufferGetBytesPerRowOfPlane(b, p) : CVPixelBufferGetBytesPerRow(b);
        for (size_t j = 0; j < h; j++) for (size_t i = 0; i < w; i++) { const double d = (double)x[j * sx + i] - y[j * sy + i]; sum += d * d; }
        n += (double)w * h;
    }
    CVPixelBufferUnlockBaseAddress(a, 1); CVPixelBufferUnlockBaseAddress(b, 1);
    return sum == 0 ? 99 : 10 * log10(255.0 * 255.0 * n / sum);
}

// Sessions that end at awkward moments. Every accepted picture has to come back exactly once, and nothing may hang.
static atomic_int back, backOk, closed;
static VTCompressionSessionRef closing;
static void counted(void *ref, void *frame, OSStatus st, VTEncodeInfoFlags fl, CMSampleBufferRef sb) {
    (void)frame; (void)fl;
    atomic_fetch_add(&back, 1);
    if (!st && sb) atomic_fetch_add(&backOk, 1);
    if (ref && !atomic_exchange(&closed, 1)) VTCompressionSessionInvalidate(closing);
}
static int life(CMVideoCodecType type, int w, int h) {
    static const char *names[] = {"closed right after the first picture", "closed with pictures under way", "closed from the callback", "closed without a picture", "released without closing", "twenty sessions, one after another", "closed from the callback, thirty times"};
    int bad = 0;
    for (int c = 0; c < 7; c++) {
        const BOOL inside = c == 2 || c == 6;
        const int rounds = c == 5 ? 20 : c == 6 ? 30 : 1, pictures = c == 0 ? 1 : c == 3 ? 0 : c == 5 ? 2 : 6;
        atomic_store(&back, 0); atomic_store(&backOk, 0);
        int sent = 0;
        const double t = now();
        for (int r = 0; r < rounds; r++) {
            VTCompressionSessionRef s = NULL;
            const OSStatus st = VTCompressionSessionCreate(NULL, w, h, type, (__bridge CFDictionaryRef)@{(id)kVTVideoEncoderSpecification_RequireHardwareAcceleratedVideoEncoder: getenv("RN_ALLOW_SOFTWARE") ? @NO : @YES}, NULL, NULL, counted, inside ? &closing : NULL, &s);
            if (st) { printf("  WRONG: %s: session %d\n", names[c], (int)st); return 1; }
            closing = s;
            if (inside) atomic_store(&closed, 0);
            for (int f = 0; f < pictures; f++) {
                CVPixelBufferRef pb = make(kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange, w, h);
                draw(pb, f);
                if (!VTCompressionSessionEncodeFrame(s, pb, CMTimeMake(f, 60), kCMTimeInvalid, NULL, NULL, NULL)) sent++;
                CVPixelBufferRelease(pb);
            }
            if (c != 4) VTCompressionSessionInvalidate(s);
            CFRelease(s);
        }
        usleep(200000);
        const int got = atomic_load(&back), ok = atomic_load(&backOk);
        const BOOL fine = inside ? ok >= rounds && got <= sent : c == 4 ? got <= pictures : got == sent && ok == sent && sent == rounds * pictures;
        printf("  %s: %s: %d sent, %d back, %d good, %.0f ms\n", fine ? "ok" : "WRONG", names[c], sent, got, ok, (now() - t) * 1e3 - 200);
        bad += !fine;
    }
    return bad;
}

// A page of small text on which one window moves, as a shared screen is.
static void page(CVPixelBufferRef pb, int f) {
    CVPixelBufferLockBaseAddress(pb, 0);
    const int w = (int)CVPixelBufferGetWidth(pb), h = (int)CVPixelBufferGetHeight(pb), wx = 200 + f * 6 % MAX(1, w - 900), wy = h / 4;
    for (int y = 0; y < h; y++) {
        uint8_t *p = (uint8_t *)CVPixelBufferGetBaseAddressOfPlane(pb, 0) + y * CVPixelBufferGetBytesPerRowOfPlane(pb, 0);
        for (int x = 0; x < w; x++) {
            const BOOL in = x >= wx && x < wx + 640 && y >= wy && y < wy + 400;
            const uint32_t cx = (uint32_t)(in ? x - wx : x), cy = (uint32_t)(in ? y - wy : y);
            uint32_t k = (cx / 2) * 73856093u ^ (cy / 2) * 19349663u ^ (in ? 77u : 0u);
            k = (k ^ k >> 13) * 1274126177u;
            const BOOL ink = cy % 24 < 12 && cx % 10 < 7 && (cx / 700 + cy / 480) % 3 == 0 && (cx / 10 * 2654435761u ^ cy / 24 * 40503u) % 7 > 1 && (k >> 16 & 3) == 0;
            p[x] = ink ? 210 : in ? 60 : 30;
        }
    }
    for (int y = 0; y < h / 2; y++) memset((uint8_t *)CVPixelBufferGetBaseAddressOfPlane(pb, 1) + y * CVPixelBufferGetBytesPerRowOfPlane(pb, 1), 128, (size_t)w);
    CVPixelBufferUnlockBaseAddress(pb, 0);
}

// The rate falls to 1.47 Mbit/s and the viewer keeps asking for key frames, as Discord's did on 2026-12-29: how long is the line busy with each of them.
static int narrow(CMVideoCodecType type, int w, int h) {
    enum { N = 420, EVERY = 60, DROP = 60 };
    const double rate = 1474400;
    samples = [NSMutableArray array];
    took = [NSMutableArray array];
    VTCompressionSessionRef s = NULL;
    OSStatus st = VTCompressionSessionCreate(NULL, w, h, type, (__bridge CFDictionaryRef)@{(id)kVTVideoEncoderSpecification_RequireHardwareAcceleratedVideoEncoder: getenv("RN_ALLOW_SOFTWARE") ? @NO : @YES}, NULL, NULL, encoded, NULL, &s);
    if (st) { printf("  WRONG: session %d\n", (int)st); return 1; }
    VTSessionSetProperty(s, kVTCompressionPropertyKey_RealTime, kCFBooleanTrue);
    VTSessionSetProperty(s, kVTCompressionPropertyKey_AverageBitRate, (__bridge CFTypeRef)@9000000);
    VTSessionSetProperty(s, kVTCompressionPropertyKey_ExpectedFrameRate, (__bridge CFTypeRef)@60);
    VTSessionSetProperty(s, kVTCompressionPropertyKey_MaxKeyFrameInterval, (__bridge CFTypeRef)@3600);
    const double t0 = now();
    for (int f = 0; f < N; f++) {
        CVPixelBufferRef pb = make(kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange, w, h);
        page(pb, f);
        const double left = t0 + f / 60.0 - now();
        if (left > 0) usleep((useconds_t)(left * 1e6));
        if (f == DROP) VTSessionSetProperty(s, kVTCompressionPropertyKey_AverageBitRate, (__bridge CFTypeRef)@(rate));
        t_in[f] = now();
        st = VTCompressionSessionEncodeFrame(s, pb, CMTimeMake(f, 60), kCMTimeInvalid, (__bridge CFDictionaryRef)(f && f % EVERY == 0 ? @{(id)kVTEncodeFrameOptionKey_ForceKeyFrame: @YES} : nil), (void *)(intptr_t)(f + 1), NULL);
        CVPixelBufferRelease(pb);
        if (st) break;
    }
    VTCompressionSessionCompleteFrames(s, kCMTimeInvalid);
    VTCompressionSessionInvalidate(s);
    CFRelease(s);
    if (st || (int)samples.count != N) { printf("  WRONG: %d, %d callbacks for %d pictures\n", (int)st, (int)samples.count, N); return 1; }
    double largest = 0, total = 0, other = 0;
    printf("  key frames after the drop, kB:");
    for (int f = 0; f < N; f++) {
        if ([samples[f] isKindOfClass:[NSNumber class]]) { printf("\n  WRONG: picture %d came back with %d\n", f, [samples[f] intValue]); return 1; }
        const double b = CMSampleBufferGetTotalSampleSize((__bridge CMSampleBufferRef)samples[f]);
        if (f < DROP) continue;
        total += b;
        if (f % EVERY == 0) { printf(" %.0f", b / 1e3); largest = MAX(largest, b); } else other = MAX(other, b);
    }
    const double busy = largest * 8 / rate;
    if (getenv("RN_SIZES")) for (int f = DROP - 5; f < DROP + 2 * EVERY + 25; f++) printf("%s%.1f%s", f % 20 == 15 ? "\n    " : " ", CMSampleBufferGetTotalSampleSize((__bridge CMSampleBufferRef)samples[f]) / 1e3, f % EVERY ? "" : "*");
    printf("\n  the largest keeps the line busy for %.2f s; largest other picture %.0f kB; %.2f Mbit/s for a target of %.2f\n", busy, other / 1e3, total * 8 / (N - DROP) * 60 / 1e6, rate / 1e6);
    return busy > 0.5;
}

int main(int argc, char **argv) {
    @autoreleasepool {
        setvbuf(stdout, NULL, _IOLBF, 0);
        if (argc < 6) { fprintf(stderr, "usage: %s h264|hevc 420v|420f|BGRA WIDTH HEIGHT PICTURES [lowlatency] [pace] | life | narrow\n", argv[0]); return 2; }
        const BOOL hevc = !strcmp(argv[1], "hevc");
        const OSType pf = !strcmp(argv[2], "BGRA") ? kCVPixelFormatType_32BGRA : !strcmp(argv[2], "420f") ? kCVPixelFormatType_420YpCbCr8BiPlanarFullRange : kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;
        const int w = atoi(argv[3]), h = atoi(argv[4]), n = MIN(atoi(argv[5]), 100000);
        BOOL low = NO, pace = NO;
        for (int i = 6; i < argc; i++) { low |= !strcmp(argv[i], "lowlatency"); pace |= !strcmp(argv[i], "pace"); }
        const char *plugin = getenv("RN_PLUGIN");
        if (plugin && !dlopen(plugin, RTLD_NOW)) { printf("RESULT: %s\n", dlerror()); return 1; }
        if (argc > 6 && !strcmp(argv[6], "life")) { const int b = life(hevc ? kCMVideoCodecType_HEVC : kCMVideoCodecType_H264, w, h); printf("RESULT: %s\n", b ? "WRONG" : "ok"); return b != 0; }
        if (argc > 6 && !strcmp(argv[6], "narrow")) { const int b = narrow(hevc ? kCMVideoCodecType_HEVC : kCMVideoCodecType_H264, w, h); printf("RESULT: %s\n", b ? "WRONG" : "ok"); return b != 0; }
        samples = [NSMutableArray array];
        took = [NSMutableArray array];
        int bad = 0;
#define CHECK(c, ...) do { if (!(c)) { bad++; printf("  WRONG: "); printf(__VA_ARGS__); printf("\n"); } } while (0)

        const CMVideoCodecType type = hevc ? kCMVideoCodecType_HEVC : kCMVideoCodecType_H264;
        CFArrayRef list = NULL;
        BOOL listed = NO;
        VTCopyVideoEncoderList(NULL, &list);
        for (NSDictionary *e in CFBridgingRelease(list))
            listed |= [e[(id)kVTVideoEncoderList_CodecType] unsignedIntValue] == type && [e[(id)kVTVideoEncoderList_IsHardwareAccelerated] boolValue];
        CHECK(listed, "no hardware encoder in VTCopyVideoEncoderList");

        NSMutableDictionary *spec = [@{(id)kVTVideoEncoderSpecification_RequireHardwareAcceleratedVideoEncoder: getenv("RN_ALLOW_SOFTWARE") ? @NO : @YES} mutableCopy];
        if (low) spec[(id)kVTVideoEncoderSpecification_EnableLowLatencyRateControl] = @YES;
        VTCompressionSessionRef s = NULL;
        OSStatus st = VTCompressionSessionCreate(NULL, w, h, type, (__bridge CFDictionaryRef)spec, (__bridge CFDictionaryRef)@{(id)kCVPixelBufferPixelFormatTypeKey: @(pf)}, NULL, encoded, NULL, &s);
        if (st) { printf("RESULT: session %d\n", (int)st); return 3; }
#define SET(k, v) do { const OSStatus q = VTSessionSetProperty(s, kVTCompressionPropertyKey_##k, (__bridge CFTypeRef)(v)); CHECK(!q, #k ": %d", (int)q); } while (0)
        SET(RealTime, @YES);
        SET(AllowFrameReordering, @NO);
        SET(ProfileLevel, (__bridge id)(hevc ? kVTProfileLevel_HEVC_Main_AutoLevel : kVTProfileLevel_H264_Main_AutoLevel));
        SET(AverageBitRate, @9000000);
        SET(ExpectedFrameRate, @60);
        SET(MaxKeyFrameInterval, @3600);
        if (!low) SET(DataRateLimits, (@[@(1500000), @1]));
        CFTypeRef hw = NULL;
        st = VTSessionCopyProperty(s, kVTCompressionPropertyKey_UsingHardwareAcceleratedVideoEncoder, NULL, &hw);
        printf("hardware: %s (%d)\n", hw == kCFBooleanTrue ? "yes" : "no", (int)st);
        const BOOL isHw = hw == kCFBooleanTrue;
        if (hw) CFRelease(hw);
        CHECK(isHw || getenv("RN_ALLOW_SOFTWARE"), "the session is not a hardware one");
        CFTypeRef rate = NULL;
        VTSessionCopyProperty(s, kVTCompressionPropertyKey_AverageBitRate, NULL, &rate);
        CHECK([(__bridge NSNumber *)rate intValue] == 9000000, "the rate reads back as %s", [(__bridge id)rate description].UTF8String);
        if (rate) CFRelease(rate);
        st = VTCompressionSessionPrepareToEncodeFrames(s);
        CHECK(!st, "prepare: %d", (int)st);

        const int forced = n / 2;
        NSMutableArray *src = [NSMutableArray array];
        const double t0 = now();
        for (int f = 0; f < n; f++) {
            CVPixelBufferRef pb = make(pf, w, h);
            draw(pb, f);
            if (f < 200) [src addObject:(__bridge id)pb];
            if (pace) { const double left = t0 + f / 60.0 - now(); if (left > 0) usleep((useconds_t)(left * 1e6)); }
            if (f == n / 4) SET(AverageBitRate, @12000000);
            t_in[f] = now();
            NSDictionary *opt = f == forced ? @{(id)kVTEncodeFrameOptionKey_ForceKeyFrame: @YES} : nil;
            st = VTCompressionSessionEncodeFrame(s, pb, CMTimeMake(1000 + f * 1500, 90000), CMTimeMake(1500, 90000), (__bridge CFDictionaryRef)opt, (void *)(intptr_t)(f + 1), NULL);
            CVPixelBufferRelease(pb);
            if (st) { CHECK(0, "picture %d: %d", f, (int)st); break; }
        }
        st = VTCompressionSessionCompleteFrames(s, kCMTimeInvalid);
        const double wall = now() - t0;
        CHECK(!st, "complete: %d", (int)st);
        CHECK((int)samples.count == n, "%d callbacks for %d pictures", (int)samples.count, n);
        VTCompressionSessionInvalidate(s);
        CFRelease(s);

        VTDecompressionSessionRef dec = NULL;
        decoded_t d = {0};
        int errors = 0, i = 0;
        size_t bytes = 0;
        double worst = 99;
        NSMutableString *keyList = [NSMutableString string];
        for (id o in samples) {
            const int f = i++;
            if ([o isKindOfClass:[NSNumber class]]) { errors++; if (errors < 4) printf("  picture %d came back with %d\n", f, [o intValue]); continue; }
            CMSampleBufferRef sb = (__bridge CMSampleBufferRef)o;
            bytes += CMSampleBufferGetTotalSampleSize(sb);
            const CMTime pts = CMSampleBufferGetPresentationTimeStamp(sb);
            CHECK(pts.value == 1000 + f * 1500 && pts.timescale == 90000, "picture %d has the time %lld/%d", f, pts.value, pts.timescale);
            CFArrayRef all = CMSampleBufferGetSampleAttachmentsArray(sb, false);
            CHECK(all && CFArrayGetCount(all), "picture %d has no attachments", f);
            if (all && !CFDictionaryContainsKey(CFArrayGetValueAtIndex(all, 0), kCMSampleAttachmentKey_NotSync)) [keyList appendFormat:@" %d", f];
            if (f >= 200) continue;
            if (!dec) {
                const VTDecompressionOutputCallbackRecord cb = {decoded, &d};
                st = VTDecompressionSessionCreate(NULL, CMSampleBufferGetFormatDescription(sb), (__bridge CFDictionaryRef)@{(id)kVTVideoDecoderSpecification_EnableHardwareAcceleratedVideoDecoder: @NO},
                                                  (__bridge CFDictionaryRef)@{(id)kCVPixelBufferPixelFormatTypeKey: @(pf)}, &cb, &dec);
                if (st) { CHECK(0, "decoder: %d", (int)st); break; }
            }
            st = VTDecompressionSessionDecodeFrame(dec, sb, 0, NULL, NULL);
            VTDecompressionSessionWaitForAsynchronousFrames(dec);
            if (st || d.st || !d.pb) { CHECK(0, "decoding picture %d: %d %d", f, (int)st, (int)d.st); break; }
            const double q = psnr((__bridge CVPixelBufferRef)src[f], d.pb);
            if (q < worst) worst = q;
        }
        if (dec) { VTDecompressionSessionInvalidate(dec); CFRelease(dec); }
        CHECK(!errors, "%d pictures with an error", errors);
        const BOOL sawForced = [[keyList stringByAppendingString:@" "] containsString:[NSString stringWithFormat:@" %d ", forced]];
        CHECK(!samples.count || errors || sawForced, "the forced key frame %d is missing (key frames:%s)", forced, keyList.UTF8String);
        CHECK(worst > 30, "worst PSNR %.1f dB", worst);
        NSArray *sorted = [took sortedArrayUsingSelector:@selector(compare:)];
        printf("RESULT: %s, %s %s %dx%d%s: %d pictures, %.0f a second, median %.1f ms and worst %.1f ms to the callback, %.1f Mbit/s, key frames:%s, worst PSNR %.1f dB\n", bad ? "WRONG" : "ok", argv[1], argv[2], w, h,
               low ? " low latency" : "", (int)samples.count, samples.count / wall, sorted.count ? [sorted[sorted.count / 2] doubleValue] : 0, [sorted.lastObject doubleValue], n ? bytes * 8.0 / n * 60 / 1e6 : 0,
               keyList.UTF8String, worst);
        return bad != 0;
    }
}
