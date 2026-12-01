// SPDX-License-Identifier: BSD-2-Clause-Patent
#import <AppKit/AppKit.h>

// Supply frames and stop time from the same monotonic nanosecond clock on one
// serial queue. A successful append may drop the incoming frame under load.
@interface MovieRecorder : NSObject
- (instancetype)initWithURL:(NSURL *)url;
- (BOOL)appendFrame:(NSBitmapImageRep *)frame atTime:(uint64_t)nanoseconds error:(NSError **)error;
// Stop extends the last frame to the stop time when the input is writable.
// If it is congested, the clip ends after the last sample already written.
// Exactly one finish or cancel per recording. Completion may run on any queue.
- (void)finishAtTime:(uint64_t)nanoseconds completion:(void (^)(NSError *error))completion;
- (void)cancel;
@end
