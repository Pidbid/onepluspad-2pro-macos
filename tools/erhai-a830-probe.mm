// SPDX-License-Identifier: BSD-2-Clause-Patent
// system-* uses the installed driver. MPS may enumerate it even for a private
// device, so the private MPS test requires an isolated principal class.
#import <IOSurface/IOSurface.h>
#include <algorithm>
#include <array>
#include <ctime>
#include <cstdlib>
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <MetalPerformanceShaders/MetalPerformanceShaders.h>
#import <MetalPerformanceShadersGraph/MetalPerformanceShadersGraph.h>
#import <IOKit/IOKitLib.h>
#import <objc/runtime.h>
#include <cstdio>
#include <cstring>

@protocol ErhaiAccelerator
- (id<MTLDevice>)initWithAcceleratorPort:(io_service_t)port;
@end

static id<MTLDevice> openDevice(NSURL *dir)
{
    auto service = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("AGXAccelerator"));
    if (!service) return nil;
    auto plugin = IORegistryEntryCreateCFProperty(service, CFSTR("MetalPluginName"), nullptr, 0);
    bool matches = plugin && CFEqual(plugin, CFSTR("NativeAdrenoMetal"));
    if (plugin) CFRelease(plugin);
    id<MTLDevice> device = nil;
    NSBundle *bundle = [NSBundle bundleWithURL:[dir URLByAppendingPathComponent:@"NativeAdrenoMetal.bundle"]];
    NSError *error = nil;
    if (matches && !objc_lookUpClass("NativeAdrenoMetalDevice") && [bundle loadAndReturnError:&error]) {
        Class cls = bundle.principalClass;
        const char *image = cls ? class_getImageName(cls) : nullptr;
        if (image && [[NSString stringWithUTF8String:image].stringByResolvingSymlinksInPath
                      isEqual:bundle.executablePath.stringByResolvingSymlinksInPath]) {
            id<ErhaiAccelerator, MTLDevice> driver = [cls alloc];
            device = [driver initWithAcceleratorPort:service];
        }
    }
    IOObjectRelease(service);
    if (!device) NSLog(@"private A830 plugin did not initialize: %@", error);
    return device;
}

@protocol ErhaiTarget
- (int)cpuType;
- (int)subType;
@end

@protocol ErhaiMetalQueries
- (id<MTLTexture>)newTiledTextureWithBytesNoCopy:(void *)bytes length:(NSUInteger)length
                                      descriptor:(MTLTextureDescriptor *)desc offset:(NSUInteger)offset
                                     bytesPerRow:(NSUInteger)pitch;
- (id<ErhaiTarget>)targetDeviceArchitecture;
- (BOOL)supportsCombinedMSAAStoreAndResolveAction;
- (BOOL)supportsProgrammableBlending;
- (BOOL)isFramebufferReadSupported;
@end

static bool tensorDevice(id<MTLDevice> dev)
{
    id<ErhaiMetalQueries> queries = (id<ErhaiMetalQueries>)dev;
    id<ErhaiTarget> arch = [queries targetDeviceArchitecture];
    if (!arch || arch.cpuType != 0x01000013 || arch.subType != 0x130 ||
        dev.supports32BitMSAA || [queries supportsCombinedMSAAStoreAndResolveAction] ||
        [dev supportsTextureSampleCount:2] || [dev supportsTextureSampleCount:4] ||
        ![dev supportsTextureSampleCount:1] || !MPSSupportsMTLDevice(dev)) return false;
    auto buffer = [dev newBufferWithLength:4096 options:MTLResourceStorageModeShared];
    if (!buffer || buffer.device != dev) return false;
    NSArray *shape = @[@1, @16];
    auto tensor = [[MPSGraphTensorData alloc] initWithMTLBuffer:buffer shape:shape dataType:MPSDataTypeFloat32];
    return tensor && tensor.device.metalDevice == dev && tensor.dataType == MPSDataTypeFloat32 &&
           [tensor.shape isEqual:shape];
}

static bool finished(id<MTLCommandBuffer> cb)
{
    [cb commit];
    [cb waitUntilCompleted];
    if (cb.status == MTLCommandBufferStatusCompleted && !cb.error) return true;
    NSLog(@"command failed: %@", cb.error);
    return false;
}

static bool graphAddition(id<MTLDevice> dev, id<MTLCommandQueue> queue)
{
    // Distinct operands catch both an aliased binding and a skipped write.
    float input[64], bias[64];
    for (unsigned i = 0; i < 64; ++i) {
        input[i] = (int(i) - 17) * 0.25f;
        bias[i] = (64 - i) * 0.125f;
    }
    auto src = [dev newBufferWithBytes:input length:sizeof input options:MTLResourceStorageModeShared];
    auto dst = [dev newBufferWithLength:sizeof input options:MTLResourceStorageModeShared];
    if (!src || !dst.contents) return false;
    std::memset(dst.contents, 0xff, sizeof input);
    NSArray *shape = @[@4, @16];
    auto graph = [MPSGraph new];
    auto x = [graph placeholderWithShape:shape dataType:MPSDataTypeFloat32 name:nil];
    auto y = [graph constantWithData:[NSData dataWithBytes:bias length:sizeof bias]
                               shape:shape dataType:MPSDataTypeFloat32];
    auto sum = [graph additionWithPrimaryTensor:x secondaryTensor:y name:nil];
    auto type = [[MPSGraphShapedType alloc] initWithShape:shape dataType:MPSDataTypeFloat32];
    auto device = [MPSGraphDevice deviceWithMTLDevice:dev];
    if (device.metalDevice != dev) return false;
    auto exe = [graph compileWithDevice:device feeds:@{x:type} targetTensors:@[sum]
                       targetOperations:nil compilationDescriptor:nil];
    auto in = [[MPSGraphTensorData alloc] initWithMTLBuffer:src shape:shape dataType:MPSDataTypeFloat32];
    auto out = [[MPSGraphTensorData alloc] initWithMTLBuffer:dst shape:shape dataType:MPSDataTypeFloat32];
    auto cb = [queue commandBuffer];
    if (!exe || !in || !out || cb.device != dev) return false;
    auto wrapper = [MPSCommandBuffer commandBufferWithCommandBuffer:cb];
    auto results = [exe encodeToCommandBuffer:wrapper inputsArray:@[in] resultsArray:@[out] executionDescriptor:nil];
    if (![results.firstObject.shape isEqual:shape] || wrapper.commandBuffer != cb || !finished(cb)) return false;
    const auto *actual = static_cast<const float *>(dst.contents);
    for (unsigned i = 0; i < 64; ++i) {
        if (actual[i] != input[i] + bias[i]) {
            std::fprintf(stderr, "graph[%u]: got %g, expected %g\n", i, actual[i], input[i] + bias[i]);
            return false;
        }
    }
    return true;
}

static bool noCopy(id<MTLDevice> dev, id<MTLCommandQueue> queue)
{
    struct Slice { NSUInteger offset, length; };
    for (auto [offset, length] : {Slice{0, 256}, Slice{0, 4096}, Slice{0, 4097},
                                 Slice{2552, 16}, Slice{3072, 1024}, Slice{4088, 32}}) {
        void *pages = nullptr;
        if (posix_memalign(&pages, 4096, 8192)) return false;
        auto *ptr = static_cast<uint8_t *>(pages) + offset;
        const NSUInteger expectedBytes = length;
        __block unsigned releases = 0;
        __block bool exact = false;
        auto release = ^(void *address, NSUInteger bytes) {
            ++releases;
            exact = address == ptr && bytes == expectedBytes;
        };
        bool ok = false;
        @autoreleasepool {
            const auto opts = MTLResourceStorageModeShared | MTLResourceHazardTrackingModeTracked;
            auto buffer = [dev newBufferWithBytesNoCopy:ptr length:length options:opts deallocator:release];
            if (buffer && buffer.contents == ptr && buffer.length == length && buffer.device == dev) {
                static_cast<uint8_t *>(buffer.contents)[length - 1] = 0xa5;
                ok = static_cast<uint8_t *>(ptr)[length - 1] == 0xa5 && !releases;
                if (offset) {
                    ptr[-1] = ptr[length] = 0xeb;
                    auto cb = [queue commandBuffer];
                    auto enc = [cb blitCommandEncoder];
                    [enc fillBuffer:buffer range:NSMakeRange(0, length) value:0x68];
                    [enc endEncoding];
                    ok = ok && finished(cb) && ptr[-1] == 0xeb && ptr[length] == 0xeb &&
                         std::all_of(ptr, ptr + length, [](uint8_t v) { return v == 0x68; });
                }
            }
        }
        if (!ok || releases != 1 || !exact) return false;
        for (NSUInteger bad : {NSUInteger(0), NSUIntegerMax}) {
            if ([dev newBufferWithBytesNoCopy:ptr length:bad options:MTLResourceStorageModeShared deallocator:release]) return false;
        }
        if ([dev newBufferWithBytesNoCopy:static_cast<uint8_t *>(ptr) + 1 length:length
                                   options:MTLResourceStorageModeShared deallocator:release]) return false;
        std::free(pages);
        if (releases != 1) return false;
    }
    return true;
}

static bool bulkTransfer(id<MTLDevice> dev, id<MTLCommandQueue> queue)
{
    // Two dependent copies in one encoder. Include a partial last row, nonzero
    // offsets, high-bit data and guards on both sides of each destination.
    constexpr NSUInteger size = 3 * 262144 + 64, capacity = size + 256;
    auto src = [dev newBufferWithLength:capacity options:MTLResourceStorageModeShared];
    auto tmp = [dev newBufferWithLength:capacity options:MTLResourceStorageModeShared];
    auto dst = [dev newBufferWithLength:capacity options:MTLResourceStorageModeShared];
    if (!src.contents || !tmp.contents || !dst.contents) return false;
    auto *input = static_cast<uint8_t *>(src.contents);
    for (NSUInteger i = 0; i < capacity; ++i) input[i] = uint8_t(i * 37 + (i >> 8) + (i >> 18));
    std::memset(tmp.contents, 0x37, capacity);
    std::memset(dst.contents, 0xa5, capacity);
    auto cb = [queue commandBuffer];
    auto enc = [cb blitCommandEncoder];
    [enc copyFromBuffer:src sourceOffset:64 toBuffer:tmp destinationOffset:128 size:size];
    [enc copyFromBuffer:tmp sourceOffset:128 toBuffer:dst destinationOffset:192 size:size];
    [enc endEncoding];
    if (!finished(cb)) return false;
    auto check = [&](id<MTLBuffer> buf, NSUInteger off, uint8_t guard) {
        auto *out = static_cast<const uint8_t *>(buf.contents);
        for (NSUInteger i = 0; i < capacity; ++i) {
            const auto expected = i >= off && i < off + size ? input[i - off + 64] : guard;
            if (out[i] != expected) {
                std::fprintf(stderr, "bulk copy offset=%zu byte=%zu expected=%02x got=%02x\n",
                             size_t(off), size_t(i), expected, out[i]);
                return false;
            }
        }
        return true;
    };
    return check(tmp, 128, 0x37) && check(dst, 192, 0xa5);
}

@protocol StencilUsage
- (BOOL)readsStencil;
@end

static bool stencilUsage(id<MTLDevice> dev)
{
    auto desc = [MTLDepthStencilDescriptor new];
    desc.depthCompareFunction = MTLCompareFunctionLessEqual;
    desc.depthWriteEnabled = YES;
    auto check = [&](bool enabled) {
        id<StencilUsage> state = (id<StencilUsage>)[dev newDepthStencilStateWithDescriptor:desc];
        return state && bool([state readsStencil]) == enabled;
    };
    if (!check(false)) return false;
    desc.frontFaceStencil = [MTLStencilDescriptor new];
    desc.backFaceStencil = [MTLStencilDescriptor new];
    if (!check(false)) return false;
    desc.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionNever;
    if (!check(true)) return false;
    desc.frontFaceStencil = nil;
    desc.backFaceStencil.depthFailureOperation = MTLStencilOperationReplace;
    return check(true);
}

static bool bufferViewCopy(id<MTLDevice> dev, id<MTLCommandQueue> queue)
{
    constexpr NSUInteger pitch = 256, width = 45, height = 29, length = pitch * (height + 2);
    auto desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                  width:width height:height mipmapped:NO];
    desc.storageMode = MTLStorageModePrivate;
    auto src = [dev newTextureWithDescriptor:desc];
    auto seed = [dev newBufferWithLength:length options:MTLResourceStorageModeShared];
    auto backing = [dev newBufferWithLength:length options:MTLResourceStorageModeShared];
    auto readback = [dev newBufferWithLength:length options:MTLResourceStorageModeShared];
    desc.storageMode = MTLStorageModeShared;
    auto dst = [backing newTextureWithDescriptor:desc offset:pitch bytesPerRow:pitch];
    if (!src || !dst || !seed.contents || !backing.contents || !readback.contents) return false;
    auto *data = static_cast<uint8_t *>(seed.contents);
    for (NSUInteger i = 0; i < length; ++i) data[i] = uint8_t(i * 3 + i / pitch);
    for (NSUInteger x : {16u, 17u, 35u}) {
        std::memset(backing.contents, 0xa5, length);
        std::memset(readback.contents, 0, length);
        auto cb = [queue commandBuffer];
        auto blit = [cb blitCommandEncoder];
        [blit copyFromBuffer:seed sourceOffset:0 sourceBytesPerRow:pitch sourceBytesPerImage:0
                  sourceSize:MTLSizeMake(width, height, 1) toTexture:src destinationSlice:0
            destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
        [blit copyFromTexture:src sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(3, 5, 0)
                   sourceSize:MTLSizeMake(11, 9, 1) toTexture:dst destinationSlice:0 destinationLevel:0
            destinationOrigin:MTLOriginMake(x, height - 9, 0)];
        // The next GPU operation must see the write, even when detiling required staging.
        [blit copyFromBuffer:backing sourceOffset:0 toBuffer:readback destinationOffset:0 size:length];
        [blit endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        const bool outside = x + 11 > width;
        if (outside ? (cb.status != MTLCommandBufferStatusError || !cb.error) :
                      (cb.status != MTLCommandBufferStatusCompleted || cb.error)) return false;
        std::array<uint8_t, length> expected;
        expected.fill(0xa5);
        if (!outside) {
            for (unsigned row = 0; row < 9; ++row)
                std::memcpy(expected.data() + (height - 8 + row) * pitch + x * 4,
                            data + (5 + row) * pitch + 3 * 4, 11 * 4);
            if (std::memcmp(readback.contents, expected.data(), length)) return false;
        }
        if (std::memcmp(backing.contents, expected.data(), length)) return false;
    }
    return true;
}

static bool transfer(id<MTLDevice> dev, id<MTLCommandQueue> queue)
{
    id<MTLBuffer> src = [dev newBufferWithLength:4096 options:MTLResourceStorageModeShared];
    id<MTLBuffer> dst = [dev newBufferWithLength:4096 options:MTLResourceStorageModeShared];
    if (!src.contents || !dst.contents) return false;
    std::memset(src.contents, 0, src.length);
    std::memset(dst.contents, 0x37, dst.length);
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    id<MTLBlitCommandEncoder> enc = [cb blitCommandEncoder];
    [enc fillBuffer:src range:NSMakeRange(64, 2048) value:0xa5];
    [enc copyFromBuffer:src sourceOffset:64 toBuffer:dst destinationOffset:128 size:2048];
    [enc endEncoding];
    if (!finished(cb)) return false;
    auto verify = [](id<MTLBuffer> buffer, const char *label, unsigned offset, uint8_t initial) {
        auto *bytes = static_cast<const uint8_t *>(buffer.contents);
        if (!bytes) return false;
        for (unsigned i = 0; i < 4096; ++i) {
            uint8_t expected = i >= offset && i < offset + 2048 ? 0xa5 : initial;
            if (bytes[i] != expected) {
                std::fprintf(stderr, "%s[%u]: expected %#x, got %#x\n", label, i, expected, bytes[i]);
                return false;
            }
        }
        return true;
    };
    const bool filled = verify(src, "fill", 64, 0);
    return verify(dst, "copy", 128, 0x37) && filled;
}

static bool compute(id<MTLDevice> dev, id<MTLCommandQueue> q, id<MTLLibrary> lib)
{
    // A partial last workgroup must leave the rest of the destination intact.
    constexpr NSUInteger count = 129, capacity = 192;
    NSError *error = nil;
    id<MTLFunction> fn = [lib newFunctionWithName:@"scale_and_offset"];
    if (!fn) return false;
    auto pipeline = [dev newComputePipelineStateWithFunction:fn error:&error];
    if (!pipeline) { NSLog(@"compute pipeline: %@", error); return false; }
    auto src = [dev newBufferWithLength:capacity * sizeof(float) options:MTLResourceStorageModeShared];
    auto dst = [dev newBufferWithLength:capacity * sizeof(float) options:MTLResourceStorageModeShared];
    if (!src.contents || !dst.contents) return false;
    const float scale = 3.0f;
    for (NSUInteger i = 0; i < capacity; ++i) {
        static_cast<float *>(src.contents)[i] = float(i + 1);
        static_cast<float *>(dst.contents)[i] = -1.0f;
    }
    auto cb = [q commandBuffer];
    auto enc = [cb computeCommandEncoder];
    [enc setComputePipelineState:pipeline];
    [enc setBuffer:src offset:0 atIndex:0];
    [enc setBuffer:dst offset:0 atIndex:1];
    [enc setBytes:&scale length:sizeof(scale) atIndex:2];
    [enc dispatchThreads:MTLSizeMake(count, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
    [enc endEncoding];
    if (!finished(cb)) return false;
    const auto *out = static_cast<const float *>(dst.contents);
    for (NSUInteger i = 0; i < capacity; ++i) {
        const float expected = i < count ? float(i + 1) * scale + float(i) : -1.0f;
        if (out[i] != expected) {
            std::fprintf(stderr, "compute[%zu]: expected %g, got %g\n", size_t(i), expected, out[i]);
            return false;
        }
    }
    return true;
}

static bool exchangeWaves(id<MTLDevice> dev, id<MTLCommandQueue> queue, id<MTLLibrary> lib, bool wide)
{
    auto fn = [lib newFunctionWithName:wide ? @"exchange_waves_wide" : @"exchange_waves"];
    if (!fn) return false;
    NSError *error = nil;
    auto pipeline = [dev newComputePipelineStateWithFunction:fn error:&error];
    if (!pipeline) { NSLog(@"barrier pipeline: %@", error); return false; }
    const NSUInteger lanes = pipeline.maxTotalThreadsPerThreadgroup;
    if (lanes < (wide ? 256u : 512u) || lanes >= 1024 || lanes % 128) return false;
    const NSUInteger words = (wide ? 24 : 18) * 4;
    auto buffer = [dev newBufferWithLength:lanes * words * sizeof(uint32_t) options:MTLResourceStorageModeShared];
    auto *data = static_cast<uint32_t *>(buffer.contents);
    if (!data) return false;
    for (NSUInteger i = 0; i < lanes * words; ++i) data[i] = i;
    auto cb = [queue commandBuffer];
    auto enc = [cb computeCommandEncoder];
    [enc setComputePipelineState:pipeline];
    [enc setBuffer:buffer offset:0 atIndex:0];
    [enc dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(lanes, 1, 1)];
    [enc endEncoding];
    if (!finished(cb)) return false;
    for (NSUInteger i = 0; i < lanes * words; ++i) {
        if (data[i] != ((i / words) ^ 64u) * words + i % words) return false;
    }
    std::printf("barrier lanes=%lu verified=%lu words\n", lanes, lanes * words);
    return true;
}

static bool clientStorage(id<MTLDevice> dev)
{
    // Browser layer geometry observed at the CoreAnimation SPI, including
    // padding and a nonzero offset into the client mapping.
    constexpr NSUInteger width = 468, height = 36, pitch = 1920, offset = 256, size = 69632;
    void *pages = nullptr;
    if (posix_memalign(&pages, 4096, size)) return false;
    bool ok = false;
    @autoreleasepool {
        auto *base = static_cast<uint8_t *>(pages);
        auto desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                      width:width height:height mipmapped:NO];
        desc.usage = MTLTextureUsageShaderRead;
        desc.storageMode = MTLStorageModeShared;
        id<ErhaiMetalQueries> device = (id<ErhaiMetalQueries>)dev;
        auto view = [device newTiledTextureWithBytesNoCopy:base length:size descriptor:desc offset:offset bytesPerRow:pitch];
        if (view && view.buffer.contents == pages && view.bufferOffset == offset && view.bufferBytesPerRow == pitch) {
            const uint32_t pixel = 0xff2b693d;
            std::memcpy(base + offset + (height - 1) * pitch + (width - 1) * 4, &pixel, sizeof pixel);
            uint32_t last = 0;
            [view getBytes:&last bytesPerRow:4 fromRegion:MTLRegionMake2D(width - 1, height - 1, 1, 1) mipmapLevel:0];
            ok = last == pixel && ![device newTiledTextureWithBytesNoCopy:base length:size - pitch
                                                            descriptor:desc offset:offset bytesPerRow:pitch];
            desc.width = desc.height = 50;
            constexpr NSUInteger shortPitch = 224, start = 32, end = start + shortPitch * 49 + 50 * 4;
            std::memcpy(base + end - sizeof pixel, &pixel, sizeof pixel);
            auto mask = [device newTiledTextureWithBytesNoCopy:base length:end descriptor:desc
                                                       offset:start bytesPerRow:shortPitch];
            last = 0;
            [mask getBytes:&last bytesPerRow:4 fromRegion:MTLRegionMake2D(49, 49, 1, 1) mipmapLevel:0];
            ok = ok && last == pixel && ![device newTiledTextureWithBytesNoCopy:base length:end - 1
                                                                 descriptor:desc offset:start bytesPerRow:shortPitch];
        }
    }
    std::free(pages);
    return ok;
}

static bool textureCompute(id<MTLDevice> dev, id<MTLCommandQueue> q, id<MTLLibrary> lib)
{
    constexpr NSUInteger width = 32, height = 8, pitch = 192, offset = 256;
    auto desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                 width:width height:height mipmapped:NO];
    desc.storageMode = MTLStorageModeShared;
    desc.usage = MTLTextureUsageShaderRead;
    auto input = [dev newBufferWithLength:4096 options:MTLResourceStorageModeShared];
    auto output = [dev newBufferWithLength:4096 options:MTLResourceStorageModeShared];
    if (!input.contents || !output.contents) return false;
    // None of these views can represent the requested 2D rectangle on Gen8.
    if ([input newTextureWithDescriptor:desc offset:offset bytesPerRow:64] ||
        [input newTextureWithDescriptor:desc offset:offset + 4 bytesPerRow:pitch] ||
        [input newTextureWithDescriptor:desc offset:offset bytesPerRow:132] ||
        [input newTextureWithDescriptor:desc offset:4096 - pitch bytesPerRow:pitch]) return false;
    auto src = [input newTextureWithDescriptor:desc offset:offset bytesPerRow:pitch];
    desc.usage = MTLTextureUsageShaderWrite;
    auto dst = [output newTextureWithDescriptor:desc offset:offset bytesPerRow:pitch];
    if (!src || !dst) return false;
    auto *in = static_cast<uint8_t *>(input.contents);
    for (NSUInteger i = 0; i < input.length; ++i) in[i] = uint8_t(i * 13 + i / pitch);
    std::memset(output.contents, 0x37, output.length);
    NSError *error = nil;
    auto fn = [lib newFunctionWithName:@"invert_texels"];
    if (!fn) return false;
    auto pipeline = [dev newComputePipelineStateWithFunction:fn error:&error];
    if (!pipeline) { NSLog(@"texture pipeline: %@", error); return false; }
    auto cb = [q commandBuffer];
    auto enc = [cb computeCommandEncoder];
    [enc setComputePipelineState:pipeline];
    [enc setTexture:src atIndex:0];
    [enc setTexture:dst atIndex:1];
    [enc dispatchThreads:MTLSizeMake(width, height, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
    [enc endEncoding];
    if (!finished(cb)) return false;
    auto *out = static_cast<const uint8_t *>(output.contents);
    for (NSUInteger i = 0; i < output.length; ++i) {
        const bool texel = i >= offset && i < offset + pitch * height && (i - offset) % pitch < width * 4;
        const uint8_t expected = texel ? ((i & 3) == 3 ? in[i] : 255 - in[i]) : 0x37;
        if (out[i] != expected) {
            std::fprintf(stderr, "texture[%zu]: expected %#x, got %#x\n", size_t(i), expected, out[i]);
            return false;
        }
    }
    return true;
}

static id<MTLRenderPipelineState> trianglePipeline(id<MTLDevice> dev, id<MTLLibrary> lib, MTLPixelFormat format)
{
    auto desc = [MTLRenderPipelineDescriptor new];
    desc.vertexFunction = [lib newFunctionWithName:@"colored_vertex"];
    desc.fragmentFunction = [lib newFunctionWithName:@"colored_fragment"];
    desc.colorAttachments[0].pixelFormat = format;
    if (!desc.vertexFunction || !desc.fragmentFunction) return nil;
    NSError *error = nil;
    auto pipeline = [dev newRenderPipelineStateWithDescriptor:desc error:&error];
    if (!pipeline) NSLog(@"render pipeline: %@", error);
    return pipeline;
}

static bool feedback(id<MTLDevice> dev, id<MTLCommandQueue> queue, id<MTLLibrary> lib)
{
    id<ErhaiMetalQueries> queries = (id<ErhaiMetalQueries>)dev;
    if (![queries supportsProgrammableBlending] || ![queries isFramebufferReadSupported]) return false;
    auto desc = [MTLRenderPipelineDescriptor new];
    desc.vertexFunction = [lib newFunctionWithName:@"colored_vertex"];
    desc.fragmentFunction = [lib newFunctionWithName:@"feedback_fragment"];
    desc.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA16Float;
    NSError *error = nil;
    auto pipeline = [dev newRenderPipelineStateWithDescriptor:desc error:&error];
    if (!pipeline) { NSLog(@"feedback pipeline: %@", error); return false; }
    auto d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA16Float
                                                               width:64 height:64 mipmapped:NO];
    d.storageMode = MTLStorageModeShared;
    d.usage = MTLTextureUsageRenderTarget;
    auto target = [dev newTextureWithDescriptor:d];
    if (!target) return false;
    auto pass = [MTLRenderPassDescriptor renderPassDescriptor];
    auto color = pass.colorAttachments[0];
    color.texture = target;
    color.loadAction = MTLLoadActionClear;
    color.clearColor = MTLClearColorMake(0.25, 0.5, 0, 1);
    color.storeAction = MTLStoreActionStore;
    const float positions[][2] = {{-1, -1}, {3, -1}, {-1, 3}, {-1, -1}, {3, -1}, {-1, 3}};
    const float colors[6][4]{};
    auto cb = [queue commandBuffer];
    auto enc = [cb renderCommandEncoderWithDescriptor:pass];
    [enc setRenderPipelineState:pipeline];
    [enc setVertexBytes:positions length:sizeof positions atIndex:0];
    [enc setVertexBytes:colors length:sizeof colors atIndex:1];
    // Two overlapping primitives in one draw; another draw covers only the right half.
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
    [enc setScissorRect:MTLScissorRect{32, 0, 32, 64}];
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [enc endEncoding];
    if (!finished(cb)) return false;
    uint16_t pixels[64 * 64][4]{};
    [target getBytes:pixels bytesPerRow:512 fromRegion:MTLRegionMake2D(0, 0, 64, 64) mipmapLevel:0];
    for (unsigned i = 0; i < 4096; ++i) {
        const auto *p = pixels[i];
        if (p[0] != (i % 64 < 32 ? 0x3a00 : 0x3c00) || p[1] != 0x3800 || p[2] || p[3] != 0x3c00) {
            std::fprintf(stderr, "feedback[%u,%u] = %04x %04x %04x %04x\n", i%64, i/64, p[0], p[1], p[2], p[3]);
            return false;
        }
    }
    return true;
}

static bool sampleLayer(id<MTLDevice> dev, id<MTLCommandQueue> queue, id<MTLLibrary> lib)
{
    auto d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                               width:8 height:8 mipmapped:NO];
    d.storageMode = MTLStorageModeShared;
    d.usage = MTLTextureUsageShaderRead;
    auto source = [dev newTextureWithDescriptor:d];
    d.usage = MTLTextureUsageRenderTarget;
    auto target = [dev newTextureWithDescriptor:d];
    if (!source || !target) return false;
    uint32_t pattern[64];
    for (unsigned i = 0; i < 64; ++i) pattern[i] = 0xff000080 | (i << 18) | ((63 - i) << 10);
    auto region = MTLRegionMake2D(0, 0, 8, 8);
    [source replaceRegion:region mipmapLevel:0 withBytes:pattern bytesPerRow:32];
    for (bool solid : {true, false}) {
        auto desc = [MTLRenderPipelineDescriptor new];
        desc.vertexFunction = [lib newFunctionWithName:@"colored_vertex"];
        desc.fragmentFunction = [lib newFunctionWithName:solid ? @"solid_fragment" : @"sampled_fragment"];
        desc.colorAttachments[0].pixelFormat = d.pixelFormat;
        NSError *error = nil;
        auto pipeline = [dev newRenderPipelineStateWithDescriptor:desc error:&error];
        if (!pipeline) { NSLog(@"layer pipeline: %@", error); return false; }
        auto pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = target;
        pass.colorAttachments[0].loadAction = MTLLoadActionClear;
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        const float positions[][2] = {{-1, -1}, {3, -1}, {-1, 3}};
        const float colors[3][4]{};
        auto cb = [queue commandBuffer];
        auto enc = [cb renderCommandEncoderWithDescriptor:pass];
        [enc setRenderPipelineState:pipeline];
        [enc setVertexBytes:positions length:sizeof positions atIndex:0];
        [enc setVertexBytes:colors length:sizeof colors atIndex:1];
        if (!solid) [enc setFragmentTexture:source atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding];
        if (!finished(cb)) return false;
        uint32_t pixels[64]{};
        [target getBytes:pixels bytesPerRow:32 fromRegion:region mipmapLevel:0];
        for (unsigned i = 0; i < 64; ++i) {
            const auto expected = solid ? 0xffff0000u : pattern[i];
            if (pixels[i] != expected) {
                std::fprintf(stderr, "%s[%u]: got %#x expected %#x\n", solid ? "solid" : "sample", i, pixels[i], expected);
                return false;
            }
        }
    }
    return true;
}

static bool triangle(id<MTLCommandQueue> q, id<MTLRenderPipelineState> pipeline, id<MTLTexture> target, float red)
{
    auto pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = target;
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    pass.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 1, 1);
    const float positions[][2] = {{-0.8f, -0.8f}, {0.8f, -0.8f}, {0, 0.8f}};
    const float colors[][4] = {{red,0,0,1}, {red,0,0,1}, {red,0,0,1}};
    auto cb = [q commandBuffer];
    auto enc = [cb renderCommandEncoderWithDescriptor:pass];
    [enc setRenderPipelineState:pipeline];
    [enc setVertexBytes:positions length:sizeof(positions) atIndex:0];
    [enc setVertexBytes:colors length:sizeof(colors) atIndex:1];
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [enc endEncoding];
    return finished(cb);
}

// Serialized render-to-fence latency, not vsync or WindowServer frame rate.
static bool surfaceBench(id<MTLDevice> dev, id<MTLCommandQueue> q, id<MTLLibrary> lib)
{
    constexpr unsigned w = 1280, h = 800, warmup = 8, samples = 120;
    auto pipeline = trianglePipeline(dev, lib, MTLPixelFormatBGRA8Unorm);
    if (!pipeline) return false;
    NSDictionary *props = @{(id)kIOSurfaceWidth: @(w), (id)kIOSurfaceHeight: @(h),
        (id)kIOSurfaceBytesPerElement: @4, (id)kIOSurfaceBytesPerRow: @(w * 4),
        (id)kIOSurfacePixelFormat: @((uint32_t)'BGRA')};
    auto tex = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                width:w height:h mipmapped:NO];
    tex.storageMode = MTLStorageModeShared;
    tex.usage = MTLTextureUsageRenderTarget;
    id<MTLTexture> targets[3];
    for (auto &t : targets) {
        IOSurfaceRef surface = IOSurfaceCreate((__bridge CFDictionaryRef)props);
        if (!surface) return false;
        t = [dev newTextureWithDescriptor:tex iosurface:surface plane:0];
        CFRelease(surface);
        if (!t || !t.iosurface) { NSLog(@"BGRA IOSurface import failed"); return false; }
    }
    std::array<uint64_t, samples> times;
    uint64_t cpu = 0;
    for (unsigned i = 0; i < warmup + samples; ++i) @autoreleasepool {
        auto target = targets[i % 3];
        const unsigned red = 64 + i;
        auto c = clock_gettime_nsec_np(CLOCK_PROCESS_CPUTIME_ID);
        auto start = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        if (!triangle(q, pipeline, target, red / 255.f)) return false;
        if (i >= warmup) {
            times[i - warmup] = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - start;
            cpu += clock_gettime_nsec_np(CLOCK_PROCESS_CPUTIME_ID) - c;
        }
        auto s = target.iosurface;
        if (IOSurfaceLock(s, kIOSurfaceLockReadOnly, nullptr) != kIOReturnSuccess) return false;
        auto *p = static_cast<const uint32_t *>(IOSurfaceGetBaseAddress(s));
        const uint32_t corner = p[0], center = p[h / 2 * (IOSurfaceGetBytesPerRow(s) / 4) + w / 2];
        if (IOSurfaceUnlock(s, kIOSurfaceLockReadOnly, nullptr) != kIOReturnSuccess) return false;
        if (center != (0xff000000u | red << 16) || corner != 0xff0000ffu) {
            std::fprintf(stderr, "frame %u expected red=%u center=%08x corner=%08x\n", i, red, center, corner);
            return false;
        }
    }
    std::sort(times.begin(), times.end());
    std::printf("BGRA %ux%u frames=%u p50=%.3fms p95=%.3fms process_cpu=%.3fms/frame\n",
                w, h, samples, times[samples/2-1] / 1e6, times[samples*95/100-1] / 1e6, cpu / 1e6 / samples);
    return true;
}

static bool tracking(id<MTLResource> resource, MTLHazardTrackingMode mode)
{
    if (resource && resource.hazardTrackingMode == mode &&
        ((resource.resourceOptions & MTLResourceHazardTrackingModeMask) >> MTLResourceHazardTrackingModeShift) == mode)
        return true;
    NSLog(@"expected tracking %lu, got %lu (options %lx) on %@", (unsigned long)mode,
          (unsigned long)resource.hazardTrackingMode, (unsigned long)resource.resourceOptions, resource);
    return false;
}

static bool fenceTransfer(id<MTLDevice> dev, id<MTLCommandQueue> queue)
{
    const auto off = MTLHazardTrackingModeUntracked, on = MTLHazardTrackingModeTracked;
    auto td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                               width:64 height:16 mipmapped:NO];
    td.storageMode = MTLStorageModePrivate;
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsagePixelFormatView;
    auto hd = [MTLHeapDescriptor new];
    hd.size = 1024 * 1024;
    hd.storageMode = td.storageMode;
    for (auto requested : {MTLHazardTrackingModeDefault, on}) {
        hd.hazardTrackingMode = requested;
        auto heap = [dev newHeapWithDescriptor:hd];
        auto expected = requested == on ? on : off;
        td.hazardTrackingMode = MTLHazardTrackingModeDefault;
        if (!heap || heap.hazardTrackingMode != expected ||
            !tracking([heap newTextureWithDescriptor:td], expected) ||
            !tracking([heap newBufferWithLength:4096 options:MTLResourceStorageModePrivate], expected)) return false;
        td.hazardTrackingMode = off;
        if (!tracking([heap newTextureWithDescriptor:td], off)) return false;
    }
    auto target = [dev newTextureWithDescriptor:td];
    td.hazardTrackingMode = MTLHazardTrackingModeDefault;
    auto view = [target newTextureViewWithPixelFormat:td.pixelFormat];
    auto dst = [dev newBufferWithLength:4096 options:MTLResourceStorageModeShared];
    auto fence = [dev newFence];
    if (!tracking(target, off) || !tracking(view, off) || !tracking(dst, on) || !fence ||
        !tracking([dev newTextureWithDescriptor:td], on) ||
        !tracking([dev newBufferWithLength:4096 options:MTLResourceHazardTrackingModeUntracked], off)) return false;
    for (unsigned frame = 0; frame < 2; ++frame) {
        auto pass = [MTLRenderPassDescriptor renderPassDescriptor];
        auto color = pass.colorAttachments[0];
        color.texture = target;
        color.loadAction = MTLLoadActionClear;
        color.storeAction = MTLStoreActionStore;
        color.clearColor = MTLClearColorMake(1-frame, frame, 0, 1);
        auto cb = [queue commandBuffer];
        auto render = [cb renderCommandEncoderWithDescriptor:pass];
        if (!render) return false;
        [render updateFence:fence afterStages:MTLRenderStageFragment];
        [render endEncoding];
        auto blit = [cb blitCommandEncoder];
        if (!blit) return false;
        [blit waitForFence:fence];
        [blit copyFromTexture:view sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0)
                    sourceSize:MTLSizeMake(64,16,1) toBuffer:dst destinationOffset:0
           destinationBytesPerRow:256 destinationBytesPerImage:0];
        [blit endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        if (cb.status != MTLCommandBufferStatusCompleted || !dst.contents) return false;
        for (unsigned i = 0; i < 1024; ++i)
            if (static_cast<const uint32_t *>(dst.contents)[i] != (frame ? 0xff00ff00u : 0xff0000ffu)) return false;
    }
    return true;
}

static bool render(id<MTLDevice> dev, id<MTLCommandQueue> q, id<MTLLibrary> lib, bool direct)
{
    auto pipeline = trianglePipeline(dev, lib, MTLPixelFormatRGBA8Unorm);
    if (!pipeline) return false;
    const NSUInteger width = direct ? 63 : 64;
    auto tex = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                width:width height:64 mipmapped:NO];
    tex.storageMode = MTLStorageModeShared;
    tex.usage = MTLTextureUsageRenderTarget;
    auto target = [dev newTextureWithDescriptor:tex];
    if (!target || !triangle(q, pipeline, target, 1)) return false;
    uint32_t pixels[64][64]{};
    [target getBytes:pixels bytesPerRow:sizeof(pixels[0]) fromRegion:MTLRegionMake2D(0, 0, width, 64) mipmapLevel:0];
    unsigned red = 0, blue = 0, misplaced = 0;
    for (unsigned y = 0; y < 64; ++y) {
        for (NSUInteger x = 0; x < width; ++x) {
            const auto pixel = pixels[y][x];
            red += pixel == 0xff0000ff;
            blue += pixel == 0xffff0000;
            // Pixel centers in Metal NDC. Allow subpixel rounding at the edges only.
            const double u = (2.0 * x + 1) / width - 1;
            const double v = 1 - (2.0 * y + 1) / 64;
            const double edge = 0.8 - v - 2 * (u < 0 ? -u : u);
            if (v > -0.799 && edge > 0.001) misplaced += pixel != 0xff0000ff;
            if (v < -0.801 || edge < -0.001) misplaced += pixel != 0xffff0000;
        }
    }
    std::printf("%zux64 center=%08x corner=%08x red=%u blue=%u misplaced=%u\n",
                size_t(width), pixels[32][32], pixels[0][0], red, blue, misplaced);
    return !misplaced && red + blue == width * 64;
}

int main(int argc, char **argv)
{
    @autoreleasepool {
        if (argc != 2) { std::fprintf(stderr, "usage: erhai-a830-probe info|system-info|no-copy|system-no-copy|blit|stencil|buffer-view|fence|compute|barrier|texture|draw|draw-direct|layer|system-layer|feedback|system-feedback|surface|system-surface|mps|system-mps|graph|system-graph\n"); return 2; }
        NSURL *dir = NSBundle.mainBundle.executableURL.URLByDeletingLastPathComponent;
        const bool systemGraph = !std::strcmp(argv[1], "system-graph");
        const bool graph = systemGraph || !std::strcmp(argv[1], "graph");
        const bool systemMps = systemGraph || !std::strcmp(argv[1], "system-mps");
        const bool systemImport = !std::strcmp(argv[1], "system-no-copy");
        const bool systemFeedback = !std::strcmp(argv[1], "system-feedback");
        const bool systemLayer = systemFeedback || !std::strcmp(argv[1], "system-layer");
        const bool systemInfo = !std::strcmp(argv[1], "system-info");
        const bool installed = systemInfo || systemMps || systemImport || systemLayer || !std::strcmp(argv[1], "system-surface");
        const bool mps = graph || systemMps || !std::strcmp(argv[1], "mps");
        if (mps && !installed) {
            auto bundle = [NSBundle bundleWithURL:[dir URLByAppendingPathComponent:@"NativeAdrenoMetal.bundle"]];
            if (![[bundle objectForInfoDictionaryKey:@"NSPrincipalClass"] isEqual:@"ErhaiProbeDevice"]) {
                std::fprintf(stderr, "mps requires a --probe-only build to avoid an Objective-C class collision\n");
                return 2;
            }
        }
        auto dev = installed ? MTLCreateSystemDefaultDevice() : openDevice(dir);
        if (!dev) return 1;
        NSLog(@"%s device: %@", installed ? "installed" : "private plugin", dev.name);
        if ((systemInfo || systemMps || systemImport || systemLayer) && ![dev isKindOfClass:NSClassFromString(@"NMV2MetalDevice")]) {
            std::fprintf(stderr, "%s requires a running NativeMetal V2 system\n", argv[1]);
            return 2;
        }
        if (systemInfo || !std::strcmp(argv[1], "info")) {
            for (SEL getter : {@selector(isDepth24Stencil8PixelFormatSupported),
                               @selector(areProgrammableSamplePositionsSupported)}) {
                if (![dev respondsToSelector:getter]) {
                    NSLog(@"Missing MTLDevice getter: %@", NSStringFromSelector(getter));
                    return 1;
                }
            }
            const bool depth24 = dev.depth24Stencil8PixelFormatSupported;
            const bool programmable = dev.programmableSamplePositionsSupported;
            std::printf("A830 %s: depth24Stencil8=%d programmableSamplePositions=%d\n", argv[1], depth24, programmable);
            return depth24 || programmable ? 1 : 0;
        }
        auto queue = [dev newCommandQueue];
        if (!queue) return 1;
        bool ok;
        if (mps) {
            ok = tensorDevice(dev) && (!graph || graphAddition(dev, queue));
        } else if (systemImport || !std::strcmp(argv[1], "no-copy")) {
            ok = noCopy(dev, queue) && clientStorage(dev);
        } else if (!std::strcmp(argv[1], "fence")) {
            ok = fenceTransfer(dev, queue);
        } else if (!std::strcmp(argv[1], "stencil")) {
            ok = stencilUsage(dev);
        } else if (!std::strcmp(argv[1], "buffer-view")) {
            ok = bufferViewCopy(dev, queue);
        } else if (!std::strcmp(argv[1], "blit")) {
            ok = transfer(dev, queue) && bulkTransfer(dev, queue);
        } else {
            NSError *error = nil;
            auto lib = [dev newLibraryWithURL:[dir URLByAppendingPathComponent:@"runtime_examples.metallib"] error:&error];
            if (!lib) { NSLog(@"library: %@", error); return 1; }
            if (!std::strcmp(argv[1], "compute")) ok = compute(dev, queue, lib);
            else if (!std::strcmp(argv[1], "barrier"))
                ok = exchangeWaves(dev, queue, lib, false) && exchangeWaves(dev, queue, lib, true);
            else if (!std::strcmp(argv[1], "texture")) ok = textureCompute(dev, queue, lib);
            else if (!std::strcmp(argv[1], "draw")) ok = render(dev, queue, lib, false);
            else if (!std::strcmp(argv[1], "draw-direct")) ok = render(dev, queue, lib, true);
            else if (systemFeedback || !std::strcmp(argv[1], "feedback")) ok = feedback(dev, queue, lib);
            else if (systemLayer || !std::strcmp(argv[1], "layer")) ok = sampleLayer(dev, queue, lib);
            else if (installed || !std::strcmp(argv[1], "surface")) ok = surfaceBench(dev, queue, lib);
            else return 2;
        }
        std::printf("A830 %s: %s\n", argv[1], ok ? "PASS" : "FAIL");
        return ok ? 0 : 1;
    }
}
