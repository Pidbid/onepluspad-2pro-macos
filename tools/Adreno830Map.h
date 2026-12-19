// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "Adreno830Fill.h"
#include "NativeAdrenoABI.h"
#include "Sm8750GpuInputs.h"
#include <atomic>
#include <cstdio>
#include <cstring>

namespace adreno830 {
// NativeAdrenoUserClient.cpp:405-424,607-624. BO granularity is the GPU's,
// independent of the page size on the machine that produced the capture.
constexpr uint32_t pageShift = 12;
constexpr uint64_t page = 1ULL << pageShift;

struct Buffer {
    uint64_t handle = 0, cpu = 0;
    uint32_t token = 0;
    bool uncertain = false;

    template<class IO>
    bool acquire(IO &io, uint64_t va, uint64_t bytes, uint32_t permissions)
    {
        NativeAdrenoAbiBoAlloc alloc{bytes, pageShift, 0};
        NativeAdrenoAbiBoAllocReply obj{};
        if (!io.call(NativeAdrenoMethodBoAlloc, &alloc, sizeof(alloc), &obj, sizeof(obj)) || !obj.handle)
            return false;
        handle = obj.handle;
        // Same non-cacheable, outer-shareable mapping as Turnip's owned BOs (0005:1068).
        NativeAdrenoAbiBoMap map{handle, va, permissions, 0, 2, 0};
        NativeAdrenoAbiBoMapReply gpu{};
        if (!io.call(NativeAdrenoMethodBoMap, &map, sizeof(map), &gpu, sizeof(gpu)) || gpu.iova != va)
            return false;
        NativeAdrenoAbiBoCpuMap request{handle};
        NativeAdrenoAbiBoCpuMapReply lease{};
        if (!io.call(NativeAdrenoMethodBoCpuMap, &request, sizeof(request), &lease, sizeof(lease)) || !lease.token) {
            // A truncated success can leave an unidentifiable lease. Only clientClose
            // can drop those views safely (NativeAdrenoPublish.cpp:770-810).
            uncertain = true;
            return false;
        }
        token = lease.token;
        uint64_t length = 0;
        return !lease.reserved && lease.bytes == bytes && io.map(token, cpu, length) && cpu && length >= bytes;
    }

    template<class IO>
    bool release(IO &io) const
    {
        if (uncertain || (cpu && !io.unmap(token, cpu))) return false;
        NativeAdrenoAbiBoCpuUnmap undo{handle, token, 0};
        if (token && !io.call(NativeAdrenoMethodBoCpuUnmap, &undo, sizeof(undo), nullptr, 0)) return false;
        NativeAdrenoAbiBoFree free{handle};
        return !handle || io.call(NativeAdrenoMethodBoFree, &free, sizeof(free), nullptr, 0);
    }
};

// One fresh connection, two disjoint mappings. No device command consumes either BO.
template<class IO>
bool stage(IO &io, const Adreno830Fill &fill)
{
    NativeAdrenoAbiParams params{};
    NativeAdrenoAbiDeviceInfo info{};
    if (!io.call(NativeAdrenoMethodQuery, nullptr, 0, &params, sizeof(params)) ||
        params.abi_version != NativeAdrenoAbiVersion ||
        !io.call(NativeAdrenoMethodGetDeviceInfo, nullptr, 0, &info, sizeof(info)) ||
        info.chip_id != SM8750_GPU_CHIP_ID || !(info.flags & NativeAdrenoDeviceClientIova)) {
        std::fprintf(stderr, "expected Sm8750Gpu with client-assigned IOVA and ABI v2\n");
        return false;
    }
    // The parser checked offset + bytes against the resource. Round only the used prefix.
    const auto roundUp = [](uint64_t n) { return (n + page - 1) & ~(page - 1); };
    if (fill.offset > UINT64_MAX - (page - 1) - fill.bytes || fill.offset % sizeof(uint32_t)) return false;
    const uint64_t targetBytes = roundUp(fill.offset + fill.bytes);
    const uint64_t ibBytes = roundUp(uint64_t(fill.ibWords) * sizeof(uint32_t));
    if (!info.va_start || info.va_start % page || info.va_size > UINT64_MAX - info.va_start ||
        targetBytes > params.max_bo_bytes || ibBytes > params.max_bo_bytes ||
        targetBytes > info.va_size || ibBytes > info.va_size - targetBytes) {
        std::fprintf(stderr, "fill does not fit this connection's BO limit or GPU window\n");
        return false;
    }
    nm::pm4_a830::A830IbBuilder ib(fill.ibWords);
    if (!fill.emit(info.va_start, ib)) return false;
    Buffer target, commands;
    // NativeAdrenoABI.h BoMap: destination RW, indirect buffer GPU read-only.
    bool ok = target.acquire(io, info.va_start, targetBytes, 3) &&
              commands.acquire(io, info.va_start + targetBytes, ibBytes, 1);
    if (ok) {
        auto *word = reinterpret_cast<volatile uint32_t *>(target.cpu + fill.offset);
        *word = ~fill.value;
        auto *stream = reinterpret_cast<void *>(commands.cpu);
        const size_t used = ib.word_count() * sizeof(uint32_t);
        std::memcpy(stream, ib.words().data(), used);
        std::atomic_thread_fence(std::memory_order_seq_cst);
        ok = *word == ~fill.value && std::memcmp(stream, ib.words().data(), used) == 0;
    }
    const bool freedCommands = commands.release(io);
    const bool freedTarget = target.release(io);
    return ok && freedCommands && freedTarget;
}
} // namespace adreno830
