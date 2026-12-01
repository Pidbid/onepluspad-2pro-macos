// SPDX-License-Identifier: BSD-2-Clause-Patent
#import "../MovieRecorder.h"
#include <stdio.h>
#include <stdlib.h>

static const uint64_t baseTime = 1000000000000000ULL;

static void require(BOOL condition, NSString *message) {
    if (!condition) {
        fprintf(stderr, "%s\n", message.UTF8String);
        exit(1);
    }
}

// Match CameraClient's interleaved RGBA format. Use saturated colours so
// the independent decoder can detect channel swaps despite JPEG quantization.
static NSBitmapImageRep *frame(NSUInteger channel, NSInteger width) {
    NSBitmapImageRep *image = [[NSBitmapImageRep alloc] initWithBitmapDataPlanes:NULL
        pixelsWide:width pixelsHigh:48 bitsPerSample:8 samplesPerPixel:4 hasAlpha:YES
        isPlanar:NO colorSpaceName:NSDeviceRGBColorSpace
        bitmapFormat:NSBitmapFormatAlphaNonpremultiplied bytesPerRow:width * 4 bitsPerPixel:32];
    require(image != nil, @"Failed to create synthetic bitmap");
    for (NSInteger y = 0; y < image.pixelsHigh; y++) {
        for (NSInteger x = 0; x < image.pixelsWide; x++) {
            uint8_t *pixel = image.bitmapData + y * image.bytesPerRow + x * 4;
            pixel[0] = pixel[1] = pixel[2] = 20;
            pixel[channel] = 220;
            pixel[3] = 255;
        }
    }
    return image;
}

static void append(MovieRecorder *recorder, NSUInteger channel, uint64_t offset) {
    NSError *error = nil;
    BOOL ok = [recorder appendFrame:frame(channel, 64) atTime:baseTime + offset error:&error];
    require(ok, error.localizedDescription ?: @"Failed to append synthetic frame");
}

static NSError *finish(MovieRecorder *recorder, uint64_t offset) {
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    __block NSError *result = nil;
    [recorder finishAtTime:baseTime + offset completion:^(NSError *error) {
        result = error;
        dispatch_semaphore_signal(done);
    }];
    require(dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 15 * NSEC_PER_SEC)) == 0,
            @"Timed out finalizing recording");
    return result;
}

static void recordFixtures(NSURL *directory) {
    MovieRecorder *movie = [[MovieRecorder alloc] initWithURL:
        [directory URLByAppendingPathComponent:@"colours.mov"]];
    append(movie, 0, 0);
    // Model a real-time source which delivers three irregularly spaced frames.
    [NSThread sleepForTimeInterval:0.2];
    append(movie, 1, 200000000);
    [NSThread sleepForTimeInterval:0.45];
    append(movie, 2, 650000000);
    NSError *error = finish(movie, 1000000000);
    require(!error, error.localizedDescription);

    MovieRecorder *single = [[MovieRecorder alloc] initWithURL:
        [directory URLByAppendingPathComponent:@"single.mov"]];
    append(single, 2, 0);
    error = finish(single, 500000000);
    require(!error, error.localizedDescription);

    MovieRecorder *empty = [[MovieRecorder alloc] initWithURL:
        [directory URLByAppendingPathComponent:@"empty.mov"]];
    require(finish(empty, 500000000) != nil, @"An empty recording reported success");

    MovieRecorder *cancelled = [[MovieRecorder alloc] initWithURL:
        [directory URLByAppendingPathComponent:@"cancelled.mov"]];
    append(cancelled, 0, 0);
    [cancelled cancel];

    MovieRecorder *resized = [[MovieRecorder alloc] initWithURL:
        [directory URLByAppendingPathComponent:@"resized.mov"]];
    append(resized, 0, 0);
    NSError *appendError = nil;
    BOOL accepted = [resized appendFrame:frame(1, 96) atTime:baseTime + 100000000 error:&appendError];
    require(!accepted && appendError, @"A frame size change must fail the recording");
    require([appendError isEqual:finish(resized, 500000000)],
            @"Finalization must report the original append failure");

    NSURL *collisionURL = [directory URLByAppendingPathComponent:@"collision.mov"];
    MovieRecorder *collision = [[MovieRecorder alloc] initWithURL:collisionURL];
    append(collision, 0, 0);
    NSData *sentinel = [@"keep this file" dataUsingEncoding:NSUTF8StringEncoding];
    require([sentinel writeToURL:collisionURL options:NSDataWritingWithoutOverwriting error:&error],
            error.localizedDescription ?: @"Could not create collision fixture");
    require(finish(collision, 500000000) != nil, @"Publishing to an occupied name reported success");
}

int main(int argc, const char **argv) {
    if (argc != 2) return 2;
    @autoreleasepool {
        NSURL *directory = [NSURL fileURLWithPath:@(argv[1]) isDirectory:YES];
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
            @autoreleasepool {
                recordFixtures(directory);
            }
            exit(0);
        });
        dispatch_main();
    }
}
