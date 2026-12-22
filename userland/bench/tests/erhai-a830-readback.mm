// SPDX-License-Identifier: BSD-2-Clause-Patent
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <cstdio>
#include "indexed_frame.h"

int crossPageReadback();

static int indexedFrame(id<MTLDevice> device)
{
    using namespace indexed_frame;
    NSString *source = @"#include <metal_stdlib>\nusing namespace metal;\n"
        "vertex float4 indexed_vertex(uint i [[vertex_id]]) {\n"
        "    const float2 v[] = {float2(-1,-1),float2(1,-1),float2(-1,1),float2(1,1)};\n"
        "    return float4(v[i],0,1); }\n"
        "fragment float4 paint() { return float4(1,0,0,1); }\n";
    NSError *error = nil;
    id<MTLLibrary> library = [device newLibraryWithSource:source options:nil error:&error];
    MTLRenderPipelineDescriptor *desc = [MTLRenderPipelineDescriptor new];
    desc.vertexFunction = [library newFunctionWithName:@"indexed_vertex"];
    desc.fragmentFunction = [library newFunctionWithName:@"paint"];
    desc.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
    id<MTLRenderPipelineState> pipeline = desc.vertexFunction && desc.fragmentFunction ?
        [device newRenderPipelineStateWithDescriptor:desc error:&error] : nil;
    if (!pipeline) {
        NSLog(@"indexed frame: pipeline setup failed on %@: %@", device.name, error);
        return 1;
    }
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
        width:width height:height mipmapped:NO];
    td.storageMode = MTLStorageModePrivate;
    td.usage = MTLTextureUsageRenderTarget;
    id<MTLTexture> target = [device newTextureWithDescriptor:td];
    id<MTLBuffer> index = [device newBufferWithBytes:indices length:sizeof indices options:MTLResourceStorageModeShared];
    id<MTLBuffer> out = [device newBufferWithLength:bytes options:MTLResourceStorageModeShared];
    id<MTLCommandQueue> queue = [device newCommandQueue];
    if (!target || !index || !out.contents || !queue) {
        std::fprintf(stderr, "indexed frame: resource creation failed\n");
        return 1;
    }
    const MTLScissorRect clips[] = {{2,3,11,7}, {7,1,9,5}};
    for (unsigned frame = 0; frame < 3; ++frame) {
        const unsigned image = frame % 2;
        std::memset(out.contents, guard, bytes);
        MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = target;
        pass.colorAttachments[0].loadAction = MTLLoadActionClear;
        pass.colorAttachments[0].clearColor = MTLClearColorMake(0, image, 1 - image, 1);
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLDepthStencilState> less = nil, lessEqual = nil;
        if (frame == 2) {
            desc.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
            pipeline = [device newRenderPipelineStateWithDescriptor:desc error:&error];
            td.pixelFormat = MTLPixelFormatDepth32Float;
            pass.depthAttachment.texture = [device newTextureWithDescriptor:td];
            pass.depthAttachment.loadAction = MTLLoadActionClear;
            pass.depthAttachment.clearDepth = 0;
            pass.depthAttachment.storeAction = MTLStoreActionDontCare;
            auto depth = [MTLDepthStencilDescriptor new];
            depth.depthCompareFunction = MTLCompareFunctionLess;
            less = [device newDepthStencilStateWithDescriptor:depth];
            depth.depthCompareFunction = MTLCompareFunctionLessEqual;
            lessEqual = [device newDepthStencilStateWithDescriptor:depth];
            if (!pipeline || !pass.depthAttachment.texture || !less || !lessEqual) {
                NSLog(@"indexed frame: depth-only setup failed: %@", error);
                return 1;
            }
        }
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> render = [cb renderCommandEncoderWithDescriptor:pass];
        if (!render) {
            std::fprintf(stderr, "indexed frame %u: no render encoder\n", frame);
            return 1;
        }
        [render setRenderPipelineState:pipeline];
        if (less) {
            // Vertex Z equals the clear: reject the full draw, then pass only inside the clip.
            [render setDepthStencilState:less];
            [render drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:6 indexType:MTLIndexTypeUInt16
                             indexBuffer:index indexBufferOffset:indexOffset];
            [render setDepthStencilState:lessEqual];
        }
        [render setScissorRect:clips[image]];
        [render drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:6 indexType:MTLIndexTypeUInt16
                         indexBuffer:index indexBufferOffset:indexOffset];
        [render endEncoding];
        // Direct device allocations are tracked: an explicit fence could mask a missing render-to-blit dependency.
        id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
        if (!blit) {
            std::fprintf(stderr, "indexed frame %u: no blit encoder\n", frame);
            return 1;
        }
        [blit copyFromTexture:target sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0)
                   sourceSize:MTLSizeMake(width,height,1) toBuffer:out destinationOffset:offset
       destinationBytesPerRow:pitch destinationBytesPerImage:0];
        [blit endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        if (cb.status != MTLCommandBufferStatusCompleted) {
            NSLog(@"indexed frame %u: status=%lu error=%@", frame, (unsigned long)cb.status, cb.error);
            return 1;
        }
        const auto *data = static_cast<const unsigned char *>(out.contents);
        size_t bad = mismatch(data, image);
        if (bad != bytes) {
            std::fprintf(stderr, "indexed frame %u: byte %zu got %02x %02x %02x %02x\n", frame, bad,
                         data[bad], data[bad+1], data[bad+2], data[bad+3]);
            return 1;
        }
    }
    std::printf("indexed frame: PASS device=%s\n", device.name.UTF8String);
    return 0;
}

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
    if (crossPageReadback()) return 1;
    @autoreleasepool {
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        if (!device) {
            std::fprintf(stderr, "A830: no default Metal device\n");
            return 1;
        }
        if (indexedFrame(device)) return 1;
        return fenceView(device);
    }
}
