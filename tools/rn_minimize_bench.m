// Minimizes and restores a screen-sized window N times, so that the Genie animation can be measured without anyone at the keyboard (tools/bench_minimize.sh).
// Usage: rn_minimize_bench [cycles] [pause seconds]
#import <Cocoa/Cocoa.h>

@interface Content : NSView @end
@implementation Content
- (void)drawRect:(NSRect)r {
    NSGradient *g = [[NSGradient alloc] initWithStartingColor:[NSColor colorWithCalibratedRed:0.1 green:0.3 blue:0.8 alpha:1] endingColor:[NSColor colorWithCalibratedRed:0.9 green:0.4 blue:0.2 alpha:1]];
    [g drawInRect:self.bounds angle:35];
    NSDictionary *a = @{NSFontAttributeName: [NSFont systemFontOfSize:22], NSForegroundColorAttributeName: NSColor.whiteColor};
    for (int i = 0; i < 40; i++) [[NSString stringWithFormat:@"Line %d: the quick brown fox jumps over the lazy dog", i] drawAtPoint:NSMakePoint(40, 30 + i * 34) withAttributes:a];
}
@end

int main(int argc, char **argv) {
    @autoreleasepool {
        const int cycles = argc > 1 ? atoi(argv[1]) : 8;
        const double pause = argc > 2 ? atof(argv[2]) : 1.8;
        NSApplication *app = [NSApplication sharedApplication];
        [app setActivationPolicy:NSApplicationActivationPolicyRegular];
        NSRect f = NSScreen.mainScreen.visibleFrame;
        NSWindow *w = [[NSWindow alloc] initWithContentRect:f styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskClosable | NSWindowStyleMaskMiniaturizable | NSWindowStyleMaskResizable backing:NSBackingStoreBuffered defer:NO];
        w.title = @"rn_minimize_bench";
        w.contentView = [[Content alloc] initWithFrame:f];
        [w setFrame:f display:YES];
        [w makeKeyAndOrderFront:nil];
        [app activateIgnoringOtherApps:YES];
        __block int n = 0;
        __block BOOL down = NO;
        [NSTimer scheduledTimerWithTimeInterval:pause repeats:YES block:^(NSTimer *t) {
            if (!down) { if (n >= cycles) { [app terminate:nil]; return; } [w miniaturize:nil]; down = YES; }
            else { [w deminiaturize:nil]; down = NO; n++; }
        }];
        [app run];
    }
    return 0;
}
