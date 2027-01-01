// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Mateusz Bierowiec and RedNavi contributors

// Whether the encoder gets the picture that was on the screen, or the one its surface held before. A window with moving stripes is captured with ScreenCaptureKit, each picture goes to the
// encoder at once, as a program that shares the screen does it, and the decoded one is compared with what the surface holds 25 ms later, when the card is surely done with it.
//
//     clang -arch x86_64 -O2 -fobjc-arc -framework AppKit -framework ScreenCaptureKit -framework VideoToolbox -framework CoreMedia -framework CoreVideo tools/rn_vt_encode_screen_test.m -o screen_test
//     RN_VT_ENCODE=1 [RN_PLUGIN=.../RedNaviMTLDriver] ./screen_test [SECONDS]      exit 0 when no picture was an old one. Needs the permission to record the screen
#import <AppKit/AppKit.h>
#import <ScreenCaptureKit/ScreenCaptureKit.h>
#import <VideoToolbox/VideoToolbox.h>
#include <dlfcn.h>

enum { COLS = 200, ROWS = 40, MOST = 2000 };
static VTCompressionSessionRef enc;
static NSRect area;
static int n;
static uint8_t *atOnce[MOST], *later[MOST];
static CMSampleBufferRef coded[MOST];
static BOOL over;

@interface Stripes : NSView @end
@implementation Stripes { int t; }
- (void)tick { t++; self.needsDisplay = YES; }
- (void)drawRect:(NSRect)r {
    const int s = 40;
    for (int i = 0; i * s < self.bounds.size.width + s; i++) {
        [((i + t / 4) & 1 ? NSColor.whiteColor : NSColor.blackColor) set];
        NSRectFill(NSMakeRect(i * s - t * 10 % s, 0, s, self.bounds.size.height));
    }
}
@end

static uint8_t *look(CVPixelBufferRef pb) {
    uint8_t *o = malloc(COLS * ROWS);
    CVPixelBufferLockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
    const uint8_t *p = CVPixelBufferGetBaseAddressOfPlane(pb, 0);
    const size_t st = CVPixelBufferGetBytesPerRowOfPlane(pb, 0);
    for (int y = 0; y < ROWS; y++)
        for (int x = 0; x < COLS; x++) o[y * COLS + x] = p[(size_t)(area.origin.y + (y + .5) * area.size.height / ROWS) * st + (size_t)(area.origin.x + (x + .5) * area.size.width / COLS)];
    CVPixelBufferUnlockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
    return o;
}
static BOOL differs(const uint8_t *a, const uint8_t *b) {
    int d = 0;
    for (int i = 0; i < COLS * ROWS; i++) d += abs(a[i] - b[i]) > 80;
    return d > COLS * ROWS / 20;
}
static void done(void *ref, void *f, OSStatus st, VTEncodeInfoFlags fl, CMSampleBufferRef sb) {
    (void)ref; (void)fl;
    if (!st && sb) coded[(intptr_t)f] = (CMSampleBufferRef)CFRetain(sb);
}

@interface Out : NSObject <SCStreamOutput> @end
@implementation Out
- (void)stream:(SCStream *)s didOutputSampleBuffer:(CMSampleBufferRef)sb ofType:(SCStreamOutputType)t {
    CVPixelBufferRef pb = CMSampleBufferGetImageBuffer(sb);
    if (!pb || over || n >= MOST) return;
    const int i = n++;
    VTCompressionSessionEncodeFrame(enc, pb, CMTimeMake(i, 60), kCMTimeInvalid, NULL, (void *)(intptr_t)i, NULL);
    atOnce[i] = look(pb);
    CFRetain(sb);
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 25 * NSEC_PER_MSEC), dispatch_get_global_queue(0, 0), ^{ later[i] = look(CMSampleBufferGetImageBuffer(sb)); CFRelease(sb); });
}
@end

static CVPixelBufferRef shown;
static void decoded(void *ref, void *f, OSStatus st, VTDecodeInfoFlags fl, CVImageBufferRef img, CMTime pts, CMTime dur) {
    (void)ref; (void)f; (void)fl; (void)pts; (void)dur;
    if (!st && img) shown = (CVPixelBufferRef)CFRetain(img);
}

int main(int argc, char **argv) {
    @autoreleasepool {
        const double secs = argc > 1 ? atof(argv[1]) : 4;
        const char *plugin = getenv("RN_PLUGIN");
        if (plugin && !dlopen(plugin, RTLD_NOW)) { printf("RESULT: %s\n", dlerror()); return 2; }
        if (plugin) setenv("RN_VT_ENCODE", "0", 1);     // the installed plug-in is loaded later, for the window: its encoder must not take the place of this one
        [NSApplication sharedApplication];
        [NSApp setActivationPolicy:NSApplicationActivationPolicyAccessory];
        const NSSize scr = NSScreen.mainScreen.frame.size;
        const NSRect f = NSMakeRect(scr.width / 3, scr.height / 5, 1200, 800);
        NSWindow *w = [[NSWindow alloc] initWithContentRect:f styleMask:NSWindowStyleMaskBorderless backing:NSBackingStoreBuffered defer:NO];
        w.level = NSFloatingWindowLevel;
        Stripes *v = [Stripes new];
        w.contentView = v;
        [w orderFrontRegardless];
        area = NSMakeRect(f.origin.x + 10, scr.height - f.origin.y - f.size.height + 10, f.size.width - 20, f.size.height - 20);
        [NSTimer scheduledTimerWithTimeInterval:1 / 120.0 repeats:YES block:^(NSTimer *t) { (void)t; [v tick]; }];

        const int W = (int)scr.width, H = (int)scr.height;
        OSStatus st = VTCompressionSessionCreate(NULL, W, H, kCMVideoCodecType_H264, (__bridge CFDictionaryRef)@{(id)kVTVideoEncoderSpecification_RequireHardwareAcceleratedVideoEncoder: @YES}, NULL, NULL, done, NULL, &enc);
        if (st) { printf("RESULT: session %d\n", (int)st); return 2; }
        VTSessionSetProperty(enc, kVTCompressionPropertyKey_RealTime, kCFBooleanTrue);
        VTSessionSetProperty(enc, kVTCompressionPropertyKey_AverageBitRate, (__bridge CFTypeRef)@60000000);

        static SCStream *stream;
        static Out *out;
        out = [Out new];
        [SCShareableContent getShareableContentWithCompletionHandler:^(SCShareableContent *c, NSError *e) {
            if (!c.displays.count) { printf("RESULT: %s\n", e.localizedDescription.UTF8String); exit(2); }
            SCStreamConfiguration *k = [SCStreamConfiguration new];
            k.width = (size_t)W; k.height = (size_t)H; k.pixelFormat = kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange; k.minimumFrameInterval = CMTimeMake(1, 60); k.queueDepth = 8;
            stream = [[SCStream alloc] initWithFilter:[[SCContentFilter alloc] initWithDisplay:c.displays[0] excludingWindows:@[]] configuration:k delegate:nil];
            [stream addStreamOutput:out type:SCStreamOutputTypeScreen sampleHandlerQueue:dispatch_queue_create("screen", 0) error:nil];
            [stream startCaptureWithCompletionHandler:^(NSError *e2) { if (e2) { printf("RESULT: %s\n", e2.localizedDescription.UTF8String); exit(2); } }];
        }];
        [NSRunLoop.mainRunLoop runUntilDate:[NSDate dateWithTimeIntervalSinceNow:secs]];
        over = YES;
        [w orderOut:nil];
        [stream stopCaptureWithCompletionHandler:nil];
        VTCompressionSessionCompleteFrames(enc, kCMTimeInvalid);
        [NSRunLoop.mainRunLoop runUntilDate:[NSDate dateWithTimeIntervalSinceNow:.2]];
        VTCompressionSessionInvalidate(enc);

        int early = 0, old = 0, missing = 0;
        size_t bytes = 0;
        VTDecompressionSessionRef dec = NULL;
        for (int i = 0; i < n; i++) {
            if (!coded[i] || !later[i]) { missing++; continue; }
            bytes += CMSampleBufferGetTotalSampleSize(coded[i]);
            if (!dec) {
                const VTDecompressionOutputCallbackRecord cb = {decoded, NULL};
                st = VTDecompressionSessionCreate(NULL, CMSampleBufferGetFormatDescription(coded[i]), (__bridge CFDictionaryRef)@{(id)kVTVideoDecoderSpecification_EnableHardwareAcceleratedVideoDecoder: @NO},
                                                  (__bridge CFDictionaryRef)@{(id)kCVPixelBufferPixelFormatTypeKey: @(kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange)}, &cb, &dec);
                if (st) { printf("RESULT: decoder %d\n", (int)st); return 2; }
            }
            shown = NULL;
            VTDecompressionSessionDecodeFrame(dec, coded[i], 0, NULL, NULL);
            VTDecompressionSessionWaitForAsynchronousFrames(dec);
            if (!shown) { missing++; continue; }
            uint8_t *p = look(shown);
            CFRelease(shown);
            early += differs(atOnce[i], later[i]);
            old += differs(p, later[i]);
            free(p);
        }
        const BOOL ok = n > 20 && !old && !missing;
        printf("RESULT: %s, %dx%d: %d pictures, %d not finished when they were handed over, %d encoded with an old content, %d missing, %.1f Mbit/s\n", ok ? "ok" : "WRONG", W, H, n, early, old, missing, n ? bytes * 8.0 / n * 60 / 1e6 : 0);
        return !ok;
    }
}
