// SPDX-License-Identifier: BSD-2-Clause-Patent
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <cstdio>
#include <cstring>

int main() {
    @autoreleasepool {
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        if (!device) { fprintf(stderr, "no Metal device\n"); return 2; }
        NSString *source = @"#include <metal_stdlib>\nusing namespace metal;\n"
            "struct Item { uint value [[attribute(0)]]; };\n"
            "kernel void pick(Item item [[stage_in]], device uint *out [[buffer(0)]],"
            " uint t [[thread_position_in_grid]]) { out[t] = item.value; }";
        NSError *error = nil;
        id<MTLLibrary> library = [device newLibraryWithSource:source options:nil error:&error];
        if (!library) { fprintf(stderr, "%s\n", error.localizedDescription.UTF8String); return 2; }
        MTLStageInputOutputDescriptor *stage = [MTLStageInputOutputDescriptor stageInputOutputDescriptor];
        stage.attributes[0].format = MTLAttributeFormatUInt;
        stage.attributes[0].bufferIndex = 1;
        stage.attributes[0].offset = 4;
        stage.layouts[1].stride = 8;
        stage.layouts[1].stepFunction = MTLStepFunctionThreadPositionInGridX;
        stage.layouts[1].stepRate = 1;
        MTLComputePipelineDescriptor *desc = [MTLComputePipelineDescriptor new];
        desc.computeFunction = [library newFunctionWithName:@"pick"];
        desc.stageInputDescriptor = stage;
        id<MTLComputePipelineState> pipeline = [device newComputePipelineStateWithDescriptor:desc options:0 reflection:nullptr error:&error];
        if (!pipeline) { fprintf(stderr, "%s\n", error.localizedDescription.UTF8String); return 2; }
        const uint32_t data[] = {90,11,91,23,92,37,93,41,94,59,95,61};
        id<MTLBuffer> input = [device newBufferWithBytes:data length:sizeof(data) options:MTLResourceStorageModeShared];
        id<MTLCommandQueue> queue = [device newCommandQueue];
        if (!input || !queue) return 2;
        const uint32_t expected[2][3] = {{23,37,41},{37,41,59}};
        for (unsigned indirect = 0; indirect < 2; ++indirect) {
            id<MTLBuffer> output = [device newBufferWithLength:sizeof(expected[0]) options:MTLResourceStorageModeShared];
            if (!output) return 2;
            memset(output.contents, 0, output.length);
            id<MTLCommandBuffer> commands = [queue commandBuffer];
            id<MTLComputeCommandEncoder> enc = [commands computeCommandEncoder];
            if (!enc) return 2;
            [enc setComputePipelineState:pipeline];
            [enc setBuffer:output offset:0 atIndex:0];
            [enc setBuffer:input offset:0 atIndex:1];
            if (indirect) {
                MTLStageInRegionIndirectArguments args[2] = {{{0,0,0},{3,1,1}},{{2,0,0},{3,1,1}}};
                id<MTLBuffer> regions = [device newBufferWithBytes:args length:sizeof(args) options:MTLResourceStorageModeShared];
                if (!regions) return 2;
                [enc setStageInRegionWithIndirectBuffer:regions indirectBufferOffset:sizeof(args[0])];
            } else {
                [enc setStageInRegion:MTLRegionMake3D(1,0,0,3,1,1)];
            }
            [enc dispatchThreadgroups:MTLSizeMake(3,1,1) threadsPerThreadgroup:MTLSizeMake(1,1,1)];
            [enc endEncoding];
            [commands commit];
            [commands waitUntilCompleted];
            if (commands.status != MTLCommandBufferStatusCompleted) {
                fprintf(stderr, "command failed: %s\n", commands.error.localizedDescription.UTF8String);
                return 2;
            }
            auto values = static_cast<const uint32_t *>(output.contents);
            printf("stage %s: %u %u %u\n", indirect ? "indirect" : "direct", values[0], values[1], values[2]);
            if (memcmp(values, expected[indirect], sizeof(expected[0]))) return 1;
        }
        return 0;
    }
}
