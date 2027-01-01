#import <CoreImage/CoreImage.h>
// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors
//
// Plays a movie through AVPlayer, as the wallpaper extension does, pulls frames from an AVPlayerItemVideoOutput for some seconds and reports how many arrived.
// Run it while watching the CPU of VTDecoderXPCService to see whether the frames came from the VCN (RedNaviVideo bridge) or Apple's software decoder.
// Build: clang -fobjc-arc -framework Foundation -framework AVFoundation -framework CoreMedia -framework CoreVideo -framework QuartzCore -framework CoreImage -framework CoreGraphics -framework Metal tools/rn_avplayer_test.m -o rn_avplayer_test
#import <AVFoundation/AVFoundation.h>
#import <Metal/Metal.h>
#import <QuartzCore/QuartzCore.h>

int main(int argc, char **argv) {
    @autoreleasepool {
        if (argc < 2) { fprintf(stderr, "usage: %s movie [seconds]\n", argv[0]); return 2; }
        const double secs = argc > 2 ? atof(argv[2]) : 10;
        (void)MTLCreateSystemDefaultDevice();
        AVPlayerItem *item = [AVPlayerItem playerItemWithURL:[NSURL fileURLWithPath:@(argv[1])]];
        AVPlayerItemVideoOutput *vo = [[AVPlayerItemVideoOutput alloc] initWithPixelBufferAttributes:@{(id)kCVPixelBufferIOSurfacePropertiesKey: @{}}];
        [item addOutput:vo];
        AVPlayer *p = [AVPlayer playerWithPlayerItem:item];
        [p play];
        int got = 0;
        OSType fmt = 0;
        const CFTimeInterval t0 = CACurrentMediaTime();
        while (CACurrentMediaTime() - t0 < secs) {
            CMTime t = [vo itemTimeForHostTime:CACurrentMediaTime()];
            if ([vo hasNewPixelBufferForItemTime:t]) {
                CVPixelBufferRef pb = [vo copyPixelBufferForItemTime:t itemTimeForDisplay:NULL];
                if (pb) {
                    got++; fmt = CVPixelBufferGetPixelFormatType(pb);
                    if (got == 200 && getenv("RN_FRAME_PNG")) {   // one frame as PNG, to look at what the decoder produced
                        CIImage *ci = [CIImage imageWithCVPixelBuffer:pb];
                        CIContext *cx = [CIContext contextWithOptions:nil];
                        CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
                        [cx writePNGRepresentationOfImage:ci toURL:[NSURL fileURLWithPath:@(getenv("RN_FRAME_PNG"))] format:kCIFormatRGBA8 colorSpace:cs options:@{} error:nil];
                        CGColorSpaceRelease(cs);
                    }
                    CVPixelBufferRelease(pb);
                }
            }
            [[NSRunLoop currentRunLoop] runUntilDate:[NSDate dateWithTimeIntervalSinceNow:0.002]];
        }
        printf("%d frames in %.0f s (%.0f fps), status %ld, format %c%c%c%c\n", got, secs, got / secs, (long)item.status, (char)(fmt >> 24), (char)(fmt >> 16), (char)(fmt >> 8), (char)fmt);
    }
    return 0;
}
