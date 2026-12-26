// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Helemen7

// Moves a window with a blurred background in a circle at every display refresh, for WindowServer's work under a steady load (tools/bench_ws.sh).
// Usage: rn_move_bench [seconds]
#import <Cocoa/Cocoa.h>

int main(int argc, char **argv) {
    @autoreleasepool {
        const double seconds = argc > 1 ? atof(argv[1]) : 15;
        NSApplication *app = [NSApplication sharedApplication];
        [app setActivationPolicy:NSApplicationActivationPolicyRegular];
        const NSRect screen = NSScreen.mainScreen.visibleFrame;
        NSWindow *w = [[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, 900, 600) styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskClosable backing:NSBackingStoreBuffered defer:NO];
        w.title = @"rn_move_bench";
        NSVisualEffectView *v = [[NSVisualEffectView alloc] initWithFrame:NSMakeRect(0, 0, 900, 600)];
        v.blendingMode = NSVisualEffectBlendingModeBehindWindow; v.state = NSVisualEffectStateActive; v.material = NSVisualEffectMaterialHUDWindow;
        w.contentView = v;
        [w makeKeyAndOrderFront:nil];
        [app activateIgnoringOtherApps:YES];
        const CFTimeInterval start = CACurrentMediaTime();
        __block int moves = 0;
        [NSTimer scheduledTimerWithTimeInterval:1.0 / NSScreen.mainScreen.maximumFramesPerSecond repeats:YES block:^(NSTimer *t) {
            const double at = CACurrentMediaTime() - start;
            if (at > seconds) { printf("%d moves in %.1f s\n", moves, at); fflush(stdout); [app terminate:nil]; }
            [w setFrameOrigin:NSMakePoint(NSMidX(screen) - 450 + 350 * cos(at * 3), NSMidY(screen) - 300 + 150 * sin(at * 3))];
            moves++;
        }];
        [app run];
    }
    return 0;
}
