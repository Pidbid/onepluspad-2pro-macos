// SPDX-License-Identifier: BSD-2-Clause-Patent
// clang++ -std=c++17 -fobjc-arc -framework Foundation -framework Metal attribute_stride_probe.mm -o stride
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <cstdio>

int main() {
    @autoreleasepool {
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        if (!device) { fprintf(stderr, "No Metal device\n"); return 1; }
        NSError *error = nil;
        NSString *source = @"#include <metal_stdlib>\n"
            "using namespace metal;\n"
            "struct In { float2 p [[attribute(0)]]; };\n"
            "vertex float4 vs(In v [[stage_in]]) { return float4(v.p, 0, 1); }\n"
            "fragment float4 fs() { return float4(1, 0, 1, 1); }\n";
        id<MTLLibrary> lib = [device newLibraryWithSource:source options:nil error:&error];
        if (!lib) { NSLog(@"Metal library: %@", error); return 1; }
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2;
        vd.attributes[0].bufferIndex = 2;
        vd.layouts[2].stride = MTLBufferLayoutStrideDynamic;
        vd.layouts[2].stepFunction = MTLVertexStepFunctionPerVertex;
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs"];
        pd.fragmentFunction = [lib newFunctionWithName:@"fs"];
        pd.vertexDescriptor = vd;
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pipeline = [device newRenderPipelineStateWithDescriptor:pd error:&error];
        if (!pipeline) { NSLog(@"Render pipeline: %@", error); return 1; }

        // A full-screen triangle. Fetching at a packed float2 stride instead repeats the first vertex.
        const float vertices[][4] = {{-1, -1, -1, -1}, {3, -1, -1, -1}, {-1, 3, -1, -1}};
        id<MTLBuffer> input = [device newBufferWithBytes:vertices length:sizeof vertices options:MTLResourceStorageModeShared];
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                    width:4 height:4 mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget;
        td.storageMode = MTLStorageModeShared;
        id<MTLTexture> image = [device newTextureWithDescriptor:td];
        id<MTLCommandQueue> queue = [device newCommandQueue];
        id<MTLCommandBuffer> cmd = [queue commandBuffer];
        if (!cmd || !input || !image) { fprintf(stderr, "Metal resource allocation failed\n"); return 1; }
        MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = image;
        pass.colorAttachments[0].loadAction = MTLLoadActionClear;
        pass.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> enc = [cmd renderCommandEncoderWithDescriptor:pass];
        [enc setRenderPipelineState:pipeline];
        [enc setVertexBuffer:input offset:0 attributeStride:sizeof vertices[0] atIndex:2];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding];
        [cmd commit];
        [cmd waitUntilCompleted];
        if (cmd.status != MTLCommandBufferStatusCompleted) { NSLog(@"Metal draw: %@", cmd.error); return 1; }
        uint8_t pixels[16][4] = {};
        [image getBytes:pixels bytesPerRow:16 fromRegion:MTLRegionMake2D(0, 0, 4, 4) mipmapLevel:0];
        unsigned correct = 0;
        for (const auto &p : pixels)
            correct += p[0] == 255 && p[1] == 0 && p[2] == 255 && p[3] == 255;
        printf("stride=16 magenta=%u/16\n", correct);
        return correct == 16 ? 0 : 1;
    }
}
