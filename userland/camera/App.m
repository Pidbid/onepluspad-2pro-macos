// SPDX-License-Identifier: BSD-2-Clause-Patent
#import "CameraClient.h"
#import "MovieRecorder.h"
#include <stdatomic.h>
#include <time.h>
@interface CameraApp : NSObject <NSApplicationDelegate>
@end
@implementation CameraApp {
    NSWindow *_window; NSImageView *_view; NSTextField *_status;
    NSPopUpButton *_sensor; NSBitmapImageRep *_latest;
    NSButton *_recordButton;
    NSTextField *_movieStatus;
    MovieRecorder *_recorder;
    NSURL *_movieURL;
    BOOL _saving, _quitting;
    dispatch_queue_t _queue, _movieQueue;
    dispatch_group_t _movieFrame, _movieFinish;
    atomic_uint _generation;
}
- (void)applicationDidFinishLaunching:(NSNotification *)notification {
    (void)notification;
    _queue = dispatch_queue_create("org.unixnu.erhai-camera.capture", DISPATCH_QUEUE_SERIAL);
    _movieQueue = dispatch_queue_create("org.unixnu.erhai-camera.movie", DISPATCH_QUEUE_SERIAL);
    _movieFrame = dispatch_group_create();
    _movieFinish = dispatch_group_create();
    _window = [[NSWindow alloc] initWithContentRect:NSMakeRect(0,0,960,760)
        styleMask:NSWindowStyleMaskTitled|NSWindowStyleMaskClosable|NSWindowStyleMaskMiniaturizable|NSWindowStyleMaskResizable
        backing:NSBackingStoreBuffered defer:NO];
    _window.title = @"Erhai Camera";
    _view = [[NSImageView alloc] initWithFrame:NSMakeRect(0,76,960,684)];
    _view.imageScaling = NSImageScaleProportionallyUpOrDown;
    _view.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
    [_window.contentView addSubview:_view];
    _sensor = [[NSPopUpButton alloc] initWithFrame:NSMakeRect(16,38,140,28) pullsDown:NO];
    [_sensor addItemsWithTitles:@[@"Rear camera", @"Front camera"]];
    _sensor.target=self; _sensor.action=@selector(switchCamera:);
    [_window.contentView addSubview:_sensor];
    NSButton *photo = [NSButton buttonWithTitle:@"Take photo" target:self action:@selector(takePhoto:)];
    photo.frame=NSMakeRect(170,38,110,28); [_window.contentView addSubview:photo];
    _recordButton = [NSButton buttonWithTitle:@"Record video" target:self action:@selector(toggleMovie:)];
    _recordButton.frame = NSMakeRect(290,38,140,28);
    _recordButton.enabled = NO;
    [_window.contentView addSubview:_recordButton];
    _movieStatus = [NSTextField labelWithString:@""];
    _movieStatus.frame = NSMakeRect(16,9,928,23);
    _movieStatus.autoresizingMask = NSViewWidthSizable;
    _movieStatus.selectable = YES;
    [_window.contentView addSubview:_movieStatus];
    _status=[NSTextField labelWithString:@"Starting camera…"]; _status.frame=NSMakeRect(446,40,498,24);
    _status.autoresizingMask=NSViewWidthSizable; [_window.contentView addSubview:_status];
    NSMenu *menu=[NSMenu new]; NSMenuItem *app=[NSMenuItem new]; [menu addItem:app];
    app.submenu=[NSMenu new]; [app.submenu addItemWithTitle:@"Quit Erhai Camera" action:@selector(terminate:) keyEquivalent:@"q"];
    NSApp.mainMenu=menu;
    [_window center]; [_window makeKeyAndOrderFront:nil]; [NSApp activateIgnoringOtherApps:YES];
    [self switchCamera:nil];
}
- (void)switchCamera:(id)sender {
    (void)sender;
    if (_quitting) return;
    unsigned generation=atomic_fetch_add(&_generation,1)+1;
    unsigned sensor=(unsigned)_sensor.indexOfSelectedItem+1;
    [self finishMovie];
    _recordButton.enabled = NO;
    _latest=nil; _view.image=nil; _status.stringValue=@"Starting camera…";
    dispatch_async(_queue, ^{
        @autoreleasepool {
            CameraClient *client=[CameraClient new];
            BOOL ready=[client open] && [client start:sensor];
            NSDate *deadline=[NSDate dateWithTimeIntervalSinceNow:10];
            while (ready && generation==atomic_load(&self->_generation)) {
                @autoreleasepool {
                    NSBitmapImageRep *frame=[client frame];
                    if (!frame) {
                        if (client.lastError==kIOReturnTimeout && [deadline timeIntervalSinceNow]>0) continue;
                        break;
                    }
                    deadline=[NSDate dateWithTimeIntervalSinceNow:10];
                    uint64_t timestamp = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
                    dispatch_sync(dispatch_get_main_queue(), ^{
                        if (generation == atomic_load(&self->_generation))
                            [self acceptFrame:frame atTime:timestamp generation:generation];
                    });
                    // Capture can own at most one frame awaiting encoding and display.
                    dispatch_group_wait(self->_movieFrame, DISPATCH_TIME_FOREVER);
                }
            }
            unsigned error=client.lastError; [client close];
            dispatch_async(dispatch_get_main_queue(), ^{
                if (generation==atomic_load(&self->_generation)) {
                    self->_latest = nil;
                    self->_recordButton.enabled = NO;
                    self->_status.stringValue=[NSString stringWithFormat:@"Camera unavailable (0x%x)",error];
                    [self finishMovie];
                }
            });
        }
    });
}
- (void)showFrame:(NSBitmapImageRep *)frame {
    if (!_latest) _status.stringValue = @"Preview";
    _latest = frame;
    NSImage *image = [[NSImage alloc] initWithSize:NSMakeSize(frame.pixelsWide, frame.pixelsHigh)];
    [image addRepresentation:frame];
    _view.image = image;
    _recordButton.enabled = !_saving && !_quitting;
}
- (void)acceptFrame:(NSBitmapImageRep *)frame atTime:(uint64_t)timestamp generation:(unsigned)generation {
    MovieRecorder *recorder = _recorder;
    if (!recorder) {
        [self showFrame:frame];
        return;
    }
    // UI events enqueue appends and finish in order. The bitmap reaches AppKit
    // only after the encoder has consumed it, including on the failure path.
    dispatch_group_async(_movieFrame, _movieQueue, ^{
        // A failed append is also reported by finish, even if Stop is already queued.
        BOOL ok = [recorder appendFrame:frame atTime:timestamp error:NULL];
        dispatch_sync(dispatch_get_main_queue(), ^{
            if (!ok && self->_recorder == recorder) [self finishMovie];
            if (generation == atomic_load(&self->_generation)) [self showFrame:frame];
        });
    });
}
- (void)toggleMovie:(id)sender {
    (void)sender;
    if (_recorder) { [self finishMovie]; return; }
    if (!_latest || _saving || _quitting) return;
    NSURL *movies = [NSURL fileURLWithPath:[NSHomeDirectory() stringByAppendingPathComponent:@"Movies"] isDirectory:YES];
    NSError *error = nil;
    if (![NSFileManager.defaultManager createDirectoryAtURL:movies withIntermediateDirectories:YES attributes:nil error:&error]) {
        _movieStatus.stringValue = error.localizedDescription;
        return;
    }
    NSString *filename = [NSString stringWithFormat:@"Erhai-%@.mov", NSUUID.UUID.UUIDString];
    _movieURL = [movies URLByAppendingPathComponent:filename];
    _recorder = [[MovieRecorder alloc] initWithURL:_movieURL];
    _recordButton.title = @"Stop recording";
    _movieStatus.stringValue = @"Recording video without audio…";
}
- (void)finishMovie {
    MovieRecorder *recorder = _recorder;
    if (!recorder) return;
    NSURL *url = _movieURL;
    uint64_t end = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    _recorder = nil;
    _movieURL = nil;
    _saving = YES;
    _recordButton.enabled = NO;
    _recordButton.title = @"Record video";
    _movieStatus.stringValue = @"Saving video…";
    dispatch_group_enter(_movieFinish);
    dispatch_async(_movieQueue, ^{
        [recorder finishAtTime:end completion:^(NSError *error) {
            dispatch_async(dispatch_get_main_queue(), ^{
                self->_saving = NO;
                self->_recordButton.enabled = self->_latest != nil && !self->_quitting;
                self->_movieStatus.stringValue = error ? error.localizedDescription : url.path;
                dispatch_group_leave(self->_movieFinish);
            });
        }];
    });
}
- (void)takePhoto:(id)sender {
    (void)sender;
    if (!_latest) return;
    NSString *dir=[NSHomeDirectory() stringByAppendingPathComponent:@"Pictures"];
    NSError *error=nil;
    if (![[NSFileManager defaultManager] createDirectoryAtPath:dir withIntermediateDirectories:YES attributes:nil error:&error]) {
        _status.stringValue=error.localizedDescription; return;
    }
    NSString *file=[dir stringByAppendingPathComponent:[NSString stringWithFormat:@"Erhai-%@.png",NSUUID.UUID.UUIDString]];
    NSData *data=[_latest representationUsingType:NSBitmapImageFileTypePNG properties:@{}];
    _status.stringValue=data && [data writeToFile:file options:NSDataWritingAtomic error:&error] ? file : error.localizedDescription ?: @"PNG encoding failed";
}
- (BOOL)applicationShouldTerminateAfterLastWindowClosed:(NSApplication *)app { (void)app; return YES; }
- (NSApplicationTerminateReply)applicationShouldTerminate:(NSApplication *)app {
    (void)app;
    if (_quitting) return NSTerminateLater;
    _quitting = YES;
    atomic_fetch_add(&_generation,1);
    [self finishMovie];
    dispatch_async(_queue, ^{
        dispatch_group_notify(self->_movieFinish, dispatch_get_main_queue(), ^{
            [NSApp replyToApplicationShouldTerminate:YES];
        });
    });
    return NSTerminateLater;
}
@end
int main(void) { @autoreleasepool {
    NSApplication *app=NSApplication.sharedApplication;
    [app setActivationPolicy:NSApplicationActivationPolicyRegular];
    CameraApp *delegate=[CameraApp new]; app.delegate=delegate; [app run];
} return 0; }
