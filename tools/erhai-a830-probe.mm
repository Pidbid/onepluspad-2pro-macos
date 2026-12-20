// SPDX-License-Identifier: BSD-2-Clause-Patent
// Only the explicit system baseline opens the installed Metal device. Never mix drivers.
#import <IOSurface/IOSurface.h>
#include <algorithm>
#include <array>
#include <ctime>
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
        if (argc != 2) { std::fprintf(stderr, "usage: erhai-a830-probe info|blit|compute|draw|draw-direct|surface|system-surface\n"); return 2; }
        NSURL *dir = NSBundle.mainBundle.executableURL.URLByDeletingLastPathComponent;
        const bool baseline = !std::strcmp(argv[1], "system-surface");
        auto dev = baseline ? MTLCreateSystemDefaultDevice() : openDevice(dir);
        if (!dev) return 1;
        NSLog(@"%s device: %@", baseline ? "installed" : "private plugin", dev.name);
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
            else if (!std::strcmp(argv[1], "draw")) ok = render(dev, queue, lib, false);
            else if (!std::strcmp(argv[1], "draw-direct")) ok = render(dev, queue, lib, true);
            else if (baseline || !std::strcmp(argv[1], "surface")) ok = surfaceBench(dev, queue, lib);
            else return 2;
        }
        std::printf("A830 %s: %s\n", argv[1], ok ? "PASS" : "FAIL");
        return ok ? 0 : 1;
    }
}
