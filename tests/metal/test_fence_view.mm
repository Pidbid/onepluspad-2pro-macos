// SPDX-License-Identifier: BSD-2-Clause-Patent
// clang++ -std=c++17 -fobjc-arc -framework Foundation -framework Metal test_fence_view.mm -o view && ./view
#import <Metal/Metal.h>
#include <cstdio>
#include <cstring>

static int fenceView(id<MTLDevice> device)
{
    // Leave one guard row on each side of the buffer-backed destination.
    constexpr NSUInteger width = 64, height = 16, pitch = width * 4;
    auto desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                 width:width height:height mipmapped:NO];
    desc.storageMode = MTLStorageModePrivate;
    // The view keeps the component layout. Requesting reinterpretation can disable compression.
    desc.usage = MTLTextureUsageRenderTarget;
    desc.hazardTrackingMode = MTLHazardTrackingModeUntracked;
    auto texture = [device newTextureWithDescriptor:desc];
    auto view = [texture newTextureViewWithPixelFormat:desc.pixelFormat];
    auto output = [device newBufferWithLength:pitch * height options:MTLResourceStorageModeShared];
    const NSUInteger alignment = [device minimumLinearTextureAlignmentForPixelFormat:desc.pixelFormat];
    if (!alignment || pitch % alignment) {
        std::fprintf(stderr, "fence view: unsupported linear alignment %lu\n", alignment);
        return 2;
    }
    auto linear = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:desc.pixelFormat
                                                                   width:width height:height mipmapped:NO];
    linear.storageMode = MTLStorageModeShared;
    auto backing = [device newBufferWithLength:pitch * (height + 2) options:MTLResourceStorageModeShared];
    auto destination = [backing newTextureWithDescriptor:linear offset:pitch bytesPerRow:pitch];
    auto queue = [device newCommandQueue];
    auto fence = [device newFence];
    if (!texture || !view || !output.contents || !backing.contents || !destination || !queue || !fence) {
        std::fprintf(stderr, "fence view: setup failed on %s\n", device ? device.name.UTF8String : "no device");
        return 1;
    }
    if (texture.hazardTrackingMode != MTLHazardTrackingModeUntracked ||
        view.hazardTrackingMode != MTLHazardTrackingModeUntracked) {
        std::fprintf(stderr, "expected untracked texture and view, got %lu and %lu\n",
                     (unsigned long)texture.hazardTrackingMode, (unsigned long)view.hazardTrackingMode);
        return 1;
    }

    constexpr unsigned char rgba[][4] = {{255, 0, 0, 255}, {0, 255, 0, 255}};
    for (unsigned frame = 0; frame < 2; ++frame) {
        std::memset(output.contents, 0xa5, pitch * height);
        std::memset(backing.contents, 0xa5, backing.length);
        // Move the first written byte four bytes past a 64-byte boundary on reuse.
        const NSUInteger left = 16 + frame;
        auto pass = [MTLRenderPassDescriptor renderPassDescriptor];
        auto color = pass.colorAttachments[0];
        color.texture = texture;
        color.loadAction = MTLLoadActionClear;
        color.storeAction = MTLStoreActionStore;
        color.clearColor = frame ? MTLClearColorMake(0, 1, 0, 1) : MTLClearColorMake(1, 0, 0, 1);
        auto cb = [queue commandBuffer];
        auto render = [cb renderCommandEncoderWithDescriptor:pass];
        if (!render) {
            std::fprintf(stderr, "frame %u: no render encoder\n", frame);
            return 1;
        }
        [render updateFence:fence afterStages:MTLRenderStageFragment];
        [render endEncoding];
        auto blit = [cb blitCommandEncoder];
        if (!blit) {
            std::fprintf(stderr, "frame %u: no blit encoder\n", frame);
            return 1;
        }
        [blit waitForFence:fence];
        [blit copyFromTexture:view sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
                   sourceSize:MTLSizeMake(width, height, 1) toBuffer:output destinationOffset:0
       destinationBytesPerRow:pitch destinationBytesPerImage:0];
        [blit copyFromTexture:view sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(3, 5, 0)
                   sourceSize:MTLSizeMake(11, 9, 1) toTexture:destination destinationSlice:0
             destinationLevel:0 destinationOrigin:MTLOriginMake(left, 7, 0)];
        [blit endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        if (cb.status != MTLCommandBufferStatusCompleted) {
            NSLog(@"frame %u: command buffer status %lu: %@", frame, (unsigned long)cb.status, cb.error);
            return 1;
        }
        auto pixels = static_cast<const unsigned char *>(output.contents);
        for (NSUInteger i = 0; i < width * height; ++i) {
            if (std::memcmp(pixels + 4 * i, rgba[frame], 4)) {
                std::fprintf(stderr, "frame %u: wrong pixel at (%lu,%lu)\n", frame, i % width, i / width);
                return 1;
            }
        }
        constexpr unsigned char guard[] = {0xa5, 0xa5, 0xa5, 0xa5};
        auto bytes = static_cast<const unsigned char *>(backing.contents);
        for (NSUInteger i = 0; i < backing.length; i += 4) {
            const NSUInteger x = i % pitch / 4, row = i / pitch;
            const bool copied = row >= 8 && row < 17 && x >= left && x < left + 11;
            if (std::memcmp(bytes + i, copied ? rgba[frame] : guard, 4)) {
                std::fprintf(stderr, "frame %u: wrong buffer texture byte group at %lu\n", frame, i);
                return 1;
            }
        }
    }
    std::printf("fence view: PASS device=%s\n", device.name.UTF8String);
    return 0;
}

int main()
{
    @autoreleasepool {
        return fenceView(MTLCreateSystemDefaultDevice());
    }
}
