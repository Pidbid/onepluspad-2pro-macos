// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "Adreno830Map.h"
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>

namespace {
struct Connection {
    io_connect_t port = IO_OBJECT_NULL;

    bool call(uint32_t method, const void *in, size_t n, void *out, size_t expected) const
    {
        size_t size = expected;
        const auto kr = IOConnectCallStructMethod(port, method, in, n, out, out ? &size : nullptr);
        if (kr == KERN_SUCCESS && size == expected) return true;
        std::fprintf(stderr, "Sm8750Gpu method %u: %#x, reply %zu/%zu\n", method, kr, size, expected);
        return false;
    }

    bool map(uint32_t token, uint64_t &cpu, uint64_t &length) const
    {
        // 0049-turnip-darwin-fence-and-transport-errors.patch:324, owned WC pages.
        const auto kr = IOConnectMapMemory64(port, token, mach_task_self(), &cpu, &length,
                                             kIOMapAnywhere | kIOMapWriteCombineCache);
        if (kr != KERN_SUCCESS) {
            cpu = 0;
            std::fprintf(stderr, "CPU map: %#x\n", kr);
        }
        return kr == KERN_SUCCESS;
    }

    bool unmap(uint32_t token, uint64_t cpu) const
    {
        const auto kr = IOConnectUnmapMemory64(port, token, mach_task_self(), cpu);
        if (kr != KERN_SUCCESS) std::fprintf(stderr, "CPU unmap: %#x\n", kr);
        return kr == KERN_SUCCESS;
    }
};
} // namespace

int main(int argc, char **argv)
{
    const bool execute = argc == 3 && !std::strcmp(argv[1], "--execute-fill");
    if (argc != 2 && !execute) {
        std::fprintf(stderr, "usage: erhai-a830-map [--execute-fill] batch.bin\n");
        return 1;
    }
    Adreno830Fill fill;
    if (!fill.read(argv[argc - 1])) return 1;
    auto service = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("AGXAccelerator"));
    if (!service) {
        std::fprintf(stderr, "AGXAccelerator not found\n");
        return 1;
    }
    // Apple also publishes AGXAccelerator. Match the tablet personality before open.
    auto plugin = IORegistryEntryCreateCFProperty(service, CFSTR("MetalPluginName"), nullptr, 0);
    const bool matches = plugin && CFEqual(plugin, CFSTR("NativeAdrenoMetal"));
    if (plugin) CFRelease(plugin);
    Connection io;
    // Sm8750Gpu.cpp:12 and 0032-turnip-iokit.patch:130-131, direct plugin client.
    const auto kr = matches ? IOServiceOpen(service, mach_task_self(), 0x4147, &io.port) : kIOReturnUnsupported;
    IOObjectRelease(service);
    if (kr != KERN_SUCCESS) {
        std::fprintf(stderr, "cannot open NativeAdrenoMetal device: %#x\n", kr);
        return 1;
    }
    const bool staged = adreno830::stage(io, fill, execute);
    const auto closed = IOServiceClose(io.port);
    if (!staged || closed != KERN_SUCCESS) {
        std::fprintf(stderr, "A830 %s probe failed (close=%#x)\n", execute ? "execution" : "mapping", closed);
        return 1;
    }
    std::printf("A830 ABI v2: two BOs mapped, %u IB words CPU-verified, both released%s\n",
                fill.ibWords, execute ? "" : "; no submission");
    return 0;
}
