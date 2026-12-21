// SPDX-License-Identifier: BSD-2-Clause-Patent
// clang++ -std=c++17 -fobjc-arc -framework Foundation -framework Metal test_fence_view.mm -o view && ./view
#import <Metal/Metal.h>
#include <cstdio>
#include <cstring>

static int fenceView(id<MTLDevice> device)
{
    // One 256-byte row of RGBA8 pixels, no padding.
    constexpr NSUInteger width = 64, height = 16, pitch = width * 4;
    auto desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                 width:width height:height mipmapped:NO];
    desc.storageMode = MTLStorageModePrivate;
    desc.usage = MTLTextureUsageRenderTarget | MTLTextureUsagePixelFormatView;
    desc.hazardTrackingMode = MTLHazardTrackingModeUntracked;
    auto texture = [device newTextureWithDescriptor:desc];
    auto view = [texture newTextureViewWithPixelFormat:desc.pixelFormat];
    auto output = [device newBufferWithLength:pitch * height options:MTLResourceStorageModeShared];
    auto queue = [device newCommandQueue];
    auto fence = [device newFence];
    if (!texture || !view || !output.contents || !queue || !fence) {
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
