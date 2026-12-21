// SPDX-License-Identifier: BSD-2-Clause-Patent
// xcrun clang -O2 -fobjc-arc -framework Cocoa -framework QuartzCore -framework IOSurface -framework IOKit shadow.m -o shadow
// Run ./shadow large or ./shadow disjoint on an unlocked, otherwise idle 2x desktop.
#import <Cocoa/Cocoa.h>
#import <IOKit/IOKitLib.h>
#import <IOSurface/IOSurface.h>
#import <QuartzCore/QuartzCore.h>
#include <poll.h>
#include <sys/sysctl.h>
#include <time.h>
#include <unistd.h>
#include "ShadowSample.h"

static uint64_t now(void) { return clock_gettime_nsec_np(CLOCK_MONOTONIC); }

static void pump(uint64_t until)
{
    for (;;) @autoreleasepool {
        uint64_t t = now();
        if (t >= until) return;
        NSDate *limit = [NSDate dateWithTimeIntervalSinceNow:MIN(0.005, (until - t) / 1e9)];
        NSEvent *event = [NSApp nextEventMatchingMask:NSEventMaskAny untilDate:limit
                                             inMode:NSDefaultRunLoopMode dequeue:YES];
        if (event) [NSApp sendEvent:event];
        [NSApp updateWindows];
    }
}

static bool snapshot(struct ShadowSample *p)
{
    io_service_t service = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("NativeGopDisplay"));
    if (!service) return false;
    NSNumber *shown = CFBridgingRelease(IORegistryEntryCreateCFProperty(service, CFSTR("frames-shown"), NULL, 0));
    IOObjectRelease(service);
    if (![shown isKindOfClass:NSNumber.class]) return false;
    p->shown = shown.unsignedLongLongValue;
    char buf[2048];
    size_t size = sizeof(buf) - 1;
    if (sysctlbyname("machdep.sm8750_gpu_busy", buf, &size, NULL, 0)) return false;
    p->ns = now();
    buf[size] = 0;
    return readBusy(buf, p);
}

static NSWindow *window(NSRect rect)
{
    NSWindow *w = [[NSWindow alloc] initWithContentRect:rect styleMask:NSWindowStyleMaskBorderless
                                               backing:NSBackingStoreBuffered defer:NO];
    w.animationBehavior = NSWindowAnimationBehaviorNone;
    w.level = NSFloatingWindowLevel;
    w.ignoresMouseEvents = YES;
    w.opaque = YES;
    w.hasShadow = NO;
    w.backgroundColor = NSColor.darkGrayColor;
    [w orderFrontRegardless];
    return w;
}

static bool visible(NSWindow *w, NSRect rect)
{
    return w.backingScaleFactor == 2 && NSEqualRects(w.frame, rect) &&
           (w.occlusionState & NSWindowOcclusionStateVisible) && NSContainsRect(w.screen.frame, rect);
}

// The child owns the static window throughout both conditions. EOF also ends it if the parent exits.
static int target(NSRect rect)
{
    NSWindow *w = window(rect);
    uint64_t deadline = now() + 2000000000;
    while (!visible(w, rect) && now() < deadline) pump(now() + 10000000);
    struct pollfd input = {STDIN_FILENO, POLLIN, 0};
    for (;;) {
        pump(now() + 10000000);
        int ready = poll(&input, 1, 0);
        if (ready < 0) return 1;
        if (!ready) continue;
        char c;
        ssize_t n = read(STDIN_FILENO, &c, 1);
        if (!n) return 0;
        if (n != 1 || !visible(w, rect)) return 1;
        if (c == '0' || c == '1') w.hasShadow = c == '1';
        else if (c != '?') return 1;
        [CATransaction flush];
        char reply = w.hasShadow ? '1' : '0';
        if (write(STDOUT_FILENO, &reply, 1) != 1) return 1;
    }
}

static bool exchange(NSTask *child, char command, char expected)
{
    NSPipe *requests = child.standardInput, *responses = child.standardOutput;
    if (write(requests.fileHandleForWriting.fileDescriptor, &command, 1) != 1) return false;
    struct pollfd reply = {responses.fileHandleForReading.fileDescriptor, POLLIN, 0};
    char c;
    return poll(&reply, 1, 3000) == 1 && read(reply.fd, &c, 1) == 1 && c == expected;
}

static IOSurface *image(size_t width, size_t height, unsigned index)
{
    IOSurface *s = [[IOSurface alloc] initWithProperties:@{
        (__bridge NSString *)kIOSurfaceWidth: @(width), (__bridge NSString *)kIOSurfaceHeight: @(height),
        (__bridge NSString *)kIOSurfaceBytesPerElement: @4, (__bridge NSString *)kIOSurfacePixelFormat: @((uint32_t)'BGRA')}];
    if (!s || [s lockWithOptions:0 seed:NULL]) return nil;
    uint32_t color = 0xff27445a + index * 0x050500;
    memset_pattern4(s.baseAddress, &color, height * s.bytesPerRow);
    if ([s unlockWithOptions:0 seed:NULL]) return nil;
    return s;
}

static bool measure(NSWindow *w, NSRect rect, CALayer *layer, NSArray<IOSurface *> *images, NSTask *child)
{
    unsigned next = 0;
    puts("block,phase,shadow,start_ns,end_ns,assignments,skipped,missed,shown0,shown1,busy0,busy1,submits0,submits1,low0,low1,busy_pct,submits_s,busy_us_per_submit");
    // #410: 40 Hz, 0.8 s warmup, 3.5 s sample. Reverse the starting order on alternating blocks.
    const uint64_t period = 25000000;
    for (int block = 0; block < 5; ++block) for (int phase = 0; phase < 4; ++phase) @autoreleasepool {
        bool shadow = (phase == 1 || phase == 2) != (block % 2 != 0);
        char state = shadow ? '1' : '0';
        if (child) {
            if (!exchange(child, state, state)) return false;
        } else w.hasShadow = shadow;
        struct ShadowSample a, b;
        unsigned assigned = 0, skipped = 0;
        for (int warm = 1; warm >= 0; --warm) {
            if (!warm && (!visible(w, rect) || !snapshot(&a))) return false;
            uint64_t start = warm ? now() : a.ns;
            unsigned slots = warm ? 32 : 140;
            for (unsigned i = 0; i < slots; ++i) {
                pump(start + i * period);
                uint64_t elapsed = now() - start;
                if (elapsed >= slots * period) break;
                i = (unsigned)(elapsed / period); // Skip elapsed slots, never issue catch-up bursts.
                IOSurface *s = images[next];
                if (IOSurfaceIsInUse((__bridge IOSurfaceRef)s)) {
                    if (!warm) ++skipped;
                    continue;
                }
                [CATransaction begin];
                [CATransaction setDisableActions:YES];
                layer.contents = s;
                [CATransaction commit];
                [CATransaction flush];
                next = (next + 1) % images.count;
                if (!warm) ++assigned;
            }
            pump(start + slots * period);
        }
        struct ShadowRates r;
        if (!snapshot(&b) || !shadowRates(a, b, &r) || !visible(w, rect) || !assigned ||
            (child ? !exchange(child, '?', state) : w.hasShadow != shadow)) return false;
        printf("%d,%d,%d,%llu,%llu,%u,%u,%u,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%.4f,%.4f,%.3f\n",
               block, phase, shadow, a.ns, b.ns, assigned, skipped, 140 - assigned - skipped,
               a.shown, b.shown, a.busy, b.busy, a.submits, b.submits, a.low, b.low,
               r.busyPercent, r.submitsPerSecond, r.busyUsPerSubmit);
        fflush(stdout);
    }
    return true;
}

int main(int argc, const char **argv)
{
    @autoreleasepool {
        if (argc != 2) return 2;
        [NSApplication sharedApplication];
        [NSApp setActivationPolicy:NSApplicationActivationPolicyAccessory];
        [NSApp finishLaunching];
        NSRect screen = NSScreen.mainScreen.visibleFrame;
        CGFloat x = floor(NSMidX(screen)), y = floor(NSMidY(screen));
        NSRect still = NSMakeRect(x - 404, y - 480, 440, 960);
        if (!strcmp(argv[1], "--target")) return target(still);
        bool pair = !strcmp(argv[1], "disjoint");
        if (!pair && strcmp(argv[1], "large")) return 2;
        NSRect rect = pair ? NSMakeRect(NSMaxX(still) + 128, y - 80, 240, 160) : NSMakeRect(x - 752, y - 480, 1504, 960);
        if (!NSContainsRect(screen, rect) || (pair && !NSContainsRect(screen, still)) || NSScreen.mainScreen.backingScaleFactor != 2) return 1;
        fprintf(stderr, "screen=%s scale=2 updater=%s static=%s\n", NSStringFromRect(screen).UTF8String,
                NSStringFromRect(rect).UTF8String, pair ? NSStringFromRect(still).UTF8String : "none");
        NSWindow *w = window(rect);
        w.contentView.wantsLayer = YES;
        CALayer *layer = [CALayer layer];
        layer.frame = w.contentView.bounds;
        layer.opaque = YES;
        layer.contentsScale = 2;
        [w.contentView.layer addSublayer:layer];
        NSMutableArray *images = [NSMutableArray array];
        for (unsigned i = 0; i < 3; ++i) {
            IOSurface *s = image(rect.size.width * 2, rect.size.height * 2, i);
            if (!s) return 1;
            [images addObject:s];
        }
        NSTask *child = nil;
        if (pair) {
            child = [NSTask new];
            child.executableURL = NSBundle.mainBundle.executableURL;
            child.arguments = @[@"--target"];
            child.standardInput = [NSPipe pipe];
            child.standardOutput = [NSPipe pipe];
            if (![child launchAndReturnError:NULL]) return 1;
        }
        bool ok = measure(w, rect, layer, images, child);
        if (child) {
            [((NSPipe *)child.standardInput).fileHandleForWriting closeFile];
            [child waitUntilExit];
            ok = ok && child.terminationStatus == 0;
        }
        if (!ok) fprintf(stderr, "incomplete shadow comparison: check counters, window geometry and visibility\n");
        return ok ? 0 : 1;
    }
}
