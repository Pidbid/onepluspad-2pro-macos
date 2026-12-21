// SPDX-License-Identifier: BSD-2-Clause-Patent
// On a Metal host: clang++ -std=c++17 -fobjc-arc -framework Metal -framework Foundation test_indexed_frame.mm -o frame && ./frame
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <cstdio>
#include "indexed_frame.h"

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
    for (unsigned frame = 0; frame < 2; ++frame) {
        std::memset(out.contents, guard, bytes);
        MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = target;
        pass.colorAttachments[0].loadAction = MTLLoadActionClear;
        pass.colorAttachments[0].clearColor = MTLClearColorMake(0, frame, 1 - frame, 1);
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> render = [cb renderCommandEncoderWithDescriptor:pass];
        if (!render) {
            std::fprintf(stderr, "indexed frame %u: no render encoder\n", frame);
            return 1;
        }
        [render setRenderPipelineState:pipeline];
        [render setScissorRect:clips[frame]];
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
        size_t bad = mismatch(data, frame);
        if (bad != bytes) {
            std::fprintf(stderr, "indexed frame %u: byte %zu got %02x %02x %02x %02x\n", frame, bad,
                         data[bad], data[bad+1], data[bad+2], data[bad+3]);
            return 1;
        }
    }
    std::printf("indexed frame: PASS device=%s\n", device.name.UTF8String);
    return 0;
}

int main()
{
    @autoreleasepool {
        return indexedFrame(MTLCreateSystemDefaultDevice());
    }
}
