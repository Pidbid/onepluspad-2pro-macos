// SPDX-License-Identifier: BSD-2-Clause-Patent
#import "MovieRecorder.h"
#import <AVFoundation/AVFoundation.h>
#import <CoreMedia/CoreMedia.h>
#include <errno.h>
#include <stdio.h>

static NSError *movieError(NSString *message) {
    return [NSError errorWithDomain:@"org.unixnu.ErhaiCamera.movie" code:1
                           userInfo:@{NSLocalizedDescriptionKey: message}];
}

@implementation MovieRecorder {
    NSURL *_destination, *_stagingDirectory, *_stagedMovie;
    AVAssetWriter *_writer;
    AVAssetWriterInput *_input;
    CMVideoFormatDescriptionRef _format;
    NSData *_pendingJPEG;
    uint64_t _origin;
    int64_t _pendingMS;
    BOOL _closed;
    NSError *_failure;
}

- (instancetype)initWithURL:(NSURL *)url {
    self = [super init];
    if (self) _destination = [url copy];
    return self;
}

- (void)removeStagingDirectory {
    if (_stagingDirectory) {
        [[NSFileManager defaultManager] removeItemAtURL:_stagingDirectory error:NULL];
        _stagingDirectory = nil;
    }
}

- (void)discard {
    if (_writer.status == AVAssetWriterStatusWriting) [_writer cancelWriting];
    _pendingJPEG = nil;
    _input = nil;
    _writer = nil;
    [self removeStagingDirectory];
}

- (void)cancel {
    if (_closed) return;
    _closed = YES;
    [self discard];
}

- (void)dealloc {
    if (!_closed) [self discard];
    if (_format) CFRelease(_format);
}

- (NSError *)startWithWidth:(int32_t)width height:(int32_t)height {
    OSStatus status = CMVideoFormatDescriptionCreate(kCFAllocatorDefault, kCMVideoCodecType_JPEG,
                                                      width, height, NULL, &_format);
    if (status) return [NSError errorWithDomain:NSOSStatusErrorDomain code:status userInfo:nil];

    NSError *error = nil;
    NSFileManager *files = [NSFileManager defaultManager];
    _stagingDirectory = [files URLForDirectory:NSItemReplacementDirectory inDomain:NSUserDomainMask
                              appropriateForURL:_destination.URLByDeletingLastPathComponent create:YES error:&error];
    if (!_stagingDirectory) return error;
    _stagedMovie = [_stagingDirectory URLByAppendingPathComponent:@"capture.mov"];
    _writer = [[AVAssetWriter alloc] initWithURL:_stagedMovie fileType:AVFileTypeQuickTimeMovie error:&error];
    if (!_writer) return error;
    // AppKit already encoded each JPEG. Pass it through without requesting a
    // VideoToolbox encoder, which may be unavailable on the port.
    _input = [AVAssetWriterInput assetWriterInputWithMediaType:AVMediaTypeVideo
                                                outputSettings:nil sourceFormatHint:_format];
    _input.mediaTimeScale = 1000;
    _input.expectsMediaDataInRealTime = YES;
    if (![_writer canAddInput:_input]) return movieError(@"Cannot add the JPEG video track");
    [_writer addInput:_input];
    _writer.movieTimeScale = 1000;
    if (![_writer startWriting]) return _writer.error ?: movieError(@"Cannot start the movie");
    [_writer startSessionAtSourceTime:kCMTimeZero];
    return nil;
}

// The following frame (or the stop event) determines the duration of this
// frame. Only this one encoded frame is retained by the capture client.
- (NSError *)writePendingThrough:(int64_t)endMS {
    CMBlockBufferRef block = NULL;
    CMSampleBufferRef sample = NULL;
    size_t length = _pendingJPEG.length;
    CMSampleTimingInfo timing = { CMTimeMake(endMS - _pendingMS, 1000),
                                  CMTimeMake(_pendingMS, 1000), CMTimeMake(_pendingMS, 1000) };
    OSStatus status = CMBlockBufferCreateWithMemoryBlock(kCFAllocatorDefault, NULL, length,
                              kCFAllocatorDefault, NULL, 0, length, 0, &block);
    if (!status) status = CMBlockBufferReplaceDataBytes(_pendingJPEG.bytes, block, 0, length);
    if (!status) status = CMSampleBufferCreateReady(kCFAllocatorDefault, block, _format, 1,
                                                     1, &timing, 1, &length, &sample);
    if (block) CFRelease(block);
    if (status) return [NSError errorWithDomain:NSOSStatusErrorDomain code:status userInfo:nil];
    BOOL written = [_input appendSampleBuffer:sample];
    CFRelease(sample);
    return written ? nil : _writer.error ?: movieError(@"Cannot write a movie frame");
}

- (int64_t)millisecondsSinceStart:(uint64_t)time {
    return time > _origin ? (int64_t)((time - _origin) / 1000000) : 0;
}

- (NSError *)acceptFrame:(NSBitmapImageRep *)frame atTime:(uint64_t)time {
    if (_closed) return _failure ?: movieError(@"Recording has ended");
    NSInteger width = frame.pixelsWide, height = frame.pixelsHigh;
    if (width <= 0 || height <= 0 || width > INT32_MAX || height > INT32_MAX)
        return movieError(@"Invalid movie frame dimensions");

    if (!_writer) {
        NSError *error = [self startWithWidth:(int32_t)width height:(int32_t)height];
        if (error) return error;
        _origin = time;
    }
    if (_writer.status != AVAssetWriterStatusWriting)
        return _writer.error ?: movieError(@"Movie writer stopped");
    CMVideoDimensions dimensions = CMVideoFormatDescriptionGetDimensions(_format);
    if (dimensions.width != width || dimensions.height != height)
        return movieError(@"Frame size changed during recording");

    int64_t pts = [self millisecondsSinceStart:time];
    if (_pendingJPEG) {
        if (pts <= _pendingMS || !_input.readyForMoreMediaData) return nil;
        NSError *error = [self writePendingThrough:pts];
        if (error) return error;
    }
    _pendingJPEG = [frame representationUsingType:NSBitmapImageFileTypeJPEG
                                       properties:@{NSImageCompressionFactor: @0.8}];
    if (!_pendingJPEG.length) return movieError(@"Cannot encode a JPEG frame");
    _pendingMS = pts;
    return nil;
}

- (BOOL)appendFrame:(NSBitmapImageRep *)frame atTime:(uint64_t)nanoseconds error:(NSError **)error {
    NSError *failure = [self acceptFrame:frame atTime:nanoseconds];
    if (!failure) return YES;
    if (!_closed) _failure = failure;
    [self cancel];
    if (error) *error = failure;
    return NO;
}

- (void)finishAtTime:(uint64_t)nanoseconds completion:(void (^)(NSError *error))completion {
    if (_closed) { completion(_failure ?: movieError(@"Recording has ended")); return; }
    _closed = YES;
    if (!_pendingJPEG || _writer.status != AVAssetWriterStatusWriting) {
        NSError *error = _writer.error ?: movieError(@"No video frames to save");
        [self discard];
        completion(error);
        return;
    }
    NSError *error = nil;
    if (_input.readyForMoreMediaData) {
        int64_t endMS = MAX(_pendingMS + 1, [self millisecondsSinceStart:nanoseconds]);
        error = [self writePendingThrough:endMS];
    } else if (_pendingMS == 0) {
        error = _writer.error ?: movieError(@"No movie frame could be written");
    }
    // A congested input may never signal readiness after an I/O failure.
    // At stop, flush the already timed samples even if the last frame drops.
    _pendingJPEG = nil;
    if (error || _writer.status != AVAssetWriterStatusWriting) {
        error = error ?: _writer.error ?: movieError(@"Movie writer stopped");
        [self discard];
        completion(error);
        return;
    }
    [_input markAsFinished];
    AVAssetWriter *writer = _writer;
    [writer finishWritingWithCompletionHandler:^{
        NSError *saveError = nil;
        if (writer.status == AVAssetWriterStatusCompleted) {
            // The staging directory is on the destination volume. Publish
            // in one step and preserve a file created at the same name.
            if (renamex_np(self->_stagedMovie.fileSystemRepresentation,
                           self->_destination.fileSystemRepresentation, RENAME_EXCL) < 0) {
                saveError = [NSError errorWithDomain:NSPOSIXErrorDomain code:errno userInfo:nil];
            }
        } else {
            saveError = writer.error ?: movieError(@"Cannot finish the movie");
        }
        self->_input = nil;
        self->_writer = nil;
        [self removeStagingDirectory];
        completion(saveError);
    }];
}
@end
