// SPDX-License-Identifier: BSD-2-Clause-Patent
// Use a private device for this process only. Never enumerate the default Metal device.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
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

static bool finished(id<MTLCommandBuffer> cb)
{
    [cb commit];
    [cb waitUntilCompleted];
    if (cb.status == MTLCommandBufferStatusCompleted && !cb.error) return true;
    NSLog(@"command failed: %@", cb.error);
    return false;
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
    auto *bytes = static_cast<const uint8_t *>(dst.contents);
    for (unsigned i = 0; i < 4096; ++i)
        if (bytes[i] != (i >= 128 && i < 2176 ? 0xa5 : 0x37)) return false;
    return true;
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

static bool render(id<MTLDevice> dev, id<MTLCommandQueue> q, id<MTLLibrary> lib)
{
    auto desc = [MTLRenderPipelineDescriptor new];
    desc.vertexFunction = [lib newFunctionWithName:@"colored_vertex"];
    desc.fragmentFunction = [lib newFunctionWithName:@"colored_fragment"];
    desc.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
    if (!desc.vertexFunction || !desc.fragmentFunction) return false;
    NSError *error = nil;
    auto pipeline = [dev newRenderPipelineStateWithDescriptor:desc error:&error];
    if (!pipeline) { NSLog(@"render pipeline: %@", error); return false; }
    auto tex = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                width:64 height:64 mipmapped:NO];
    tex.storageMode = MTLStorageModeShared;
    tex.usage = MTLTextureUsageRenderTarget;
    auto target = [dev newTextureWithDescriptor:tex];
    if (!target) return false;
    auto pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = target;
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    pass.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 1, 1);
    const float positions[][2] = {{-0.8f, -0.8f}, {0.8f, -0.8f}, {0, 0.8f}};
    const float colors[][4] = {{1,0,0,1}, {1,0,0,1}, {1,0,0,1}};
    auto cb = [q commandBuffer];
    auto enc = [cb renderCommandEncoderWithDescriptor:pass];
    [enc setRenderPipelineState:pipeline];
    [enc setVertexBytes:positions length:sizeof(positions) atIndex:0];
    [enc setVertexBytes:colors length:sizeof(colors) atIndex:1];
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [enc endEncoding];
    if (!finished(cb)) return false;
    uint32_t pixels[64][64]{};
    [target getBytes:pixels bytesPerRow:sizeof(pixels[0]) fromRegion:MTLRegionMake2D(0, 0, 64, 64) mipmapLevel:0];
    return pixels[32][32] == 0xff0000ff && pixels[0][0] == 0xffff0000;
}

int main(int argc, char **argv)
{
    @autoreleasepool {
        if (argc != 2) { std::fprintf(stderr, "usage: erhai-a830-probe info|blit|compute|draw\n"); return 2; }
        NSURL *dir = NSBundle.mainBundle.executableURL.URLByDeletingLastPathComponent;
        auto dev = openDevice(dir);
        if (!dev) return 1;
        NSLog(@"private plugin device: %@", dev.name);
        if (!std::strcmp(argv[1], "info")) return 0;
        auto queue = [dev newCommandQueue];
        if (!queue) return 1;
        bool ok;
        if (!std::strcmp(argv[1], "blit")) {
            ok = transfer(dev, queue);
        } else {
            NSError *error = nil;
            auto lib = [dev newLibraryWithURL:[dir URLByAppendingPathComponent:@"runtime_examples.metallib"] error:&error];
            if (!lib) { NSLog(@"library: %@", error); return 1; }
            if (!std::strcmp(argv[1], "compute")) ok = compute(dev, queue, lib);
            else if (!std::strcmp(argv[1], "draw")) ok = render(dev, queue, lib);
            else return 2;
        }
        std::printf("A830 %s: %s\n", argv[1], ok ? "PASS" : "FAIL");
        return ok ? 0 : 1;
    }
}
