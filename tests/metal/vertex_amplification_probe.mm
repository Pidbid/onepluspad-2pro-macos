// SPDX-License-Identifier: BSD-2-Clause-Patent
// xcrun clang++ -std=c++17 -fobjc-arc -framework Foundation -framework Metal vertex_amplification_probe.mm -o amp
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <cstdio>
#include <cstring>

int main() {
    @autoreleasepool {
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        if (!device || ![device supportsVertexAmplificationCount:2]) {
            fprintf(stderr, "Metal device with amplification count 2 required\n");
            return 2;
        }
        NSString *source = @R"msl(
            #include <metal_stdlib>
            using namespace metal;
            struct Out {
                float4 position [[position]];
                float4 color;
            };
            vertex Out vertexMain(uint v [[vertex_id]], ushort id [[amplification_id]], ushort count [[amplification_count]]) {
                float2 p = float2(v == 1 ? 3 : -1, v == 2 ? 3 : -1);
                return {float4(p, 0, 1), float4(id == 0, id == 1, count != 2, 1)};
            }
            fragment float4 fragmentMain(Out in [[stage_in]]) { return in.color; }
        )msl";
        NSError *error = nil;
        id<MTLLibrary> library = [device newLibraryWithSource:source options:nil error:&error];
        if (!library) { NSLog(@"library: %@", error); return 2; }
        MTLRenderPipelineDescriptor *p = [MTLRenderPipelineDescriptor new];
        p.vertexFunction = [library newFunctionWithName:@"vertexMain"];
        p.fragmentFunction = [library newFunctionWithName:@"fragmentMain"];
        p.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        p.maxVertexAmplificationCount = 2;
        id<MTLRenderPipelineState> state = [device newRenderPipelineStateWithDescriptor:p error:&error];
        if (!state) { NSLog(@"pipeline: %@", error); return 2; }
        MTLTextureDescriptor *t = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:4 height:4 mipmapped:NO];
        t.textureType = MTLTextureType2DArray;
        t.arrayLength = 2;
        t.usage = MTLTextureUsageRenderTarget;
        t.storageMode = MTLStorageModeShared;
        id<MTLTexture> texture = [device newTextureWithDescriptor:t];
        id<MTLCommandQueue> queue = [device newCommandQueue];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        if (!texture || !cb) { fprintf(stderr, "texture or command buffer allocation failed\n"); return 2; }
        MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.renderTargetArrayLength = 2;
        pass.colorAttachments[0].texture = texture;
        pass.colorAttachments[0].loadAction = MTLLoadActionClear;
        pass.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 0);
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> encoder = [cb renderCommandEncoderWithDescriptor:pass];
        if (!encoder) { fprintf(stderr, "render encoder creation failed\n"); return 2; }
        [encoder setRenderPipelineState:state];
        MTLVertexAmplificationViewMapping views[] = {{0, 1}, {0, 0}};
        [encoder setVertexAmplificationCount:2 viewMappings:views];
        [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [encoder endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        if (cb.status != MTLCommandBufferStatusCompleted) { NSLog(@"draw: %@", cb.error); return 2; }
        const uint8_t expected[][4] = {{0, 255, 0, 255}, {255, 0, 0, 255}};
        bool correct = true;
        for (unsigned layer = 0; layer < 2; ++layer) {
            uint8_t pixels[16][4] = {};
            [texture getBytes:pixels bytesPerRow:16 bytesPerImage:sizeof(pixels) fromRegion:MTLRegionMake2D(0, 0, 4, 4) mipmapLevel:0 slice:layer];
            unsigned matches = 0;
            for (auto &pixel : pixels) matches += !memcmp(pixel, expected[layer], 4);
            printf("slice %u: RGBA %u %u %u %u (%u/16 correct)\n", layer, pixels[0][0], pixels[0][1], pixels[0][2], pixels[0][3], matches);
            correct &= matches == 16;
        }
        return correct ? 0 : 1;
    }
}
