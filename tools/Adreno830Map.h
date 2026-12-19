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

inline void drainWrites()
{
    // 0023-turnip-darwin-native-a830.patch:49-54: drain write-combined CPU stores.
#if defined(__aarch64__)
    __asm__ volatile("dsb sy" ::: "memory");
#else
    std::atomic_thread_fence(std::memory_order_seq_cst);
#endif
}

enum class Completion { Verified, Failed, Uncertain };

template<class IO>
Completion executeFill(IO &io, const Adreno830Fill &fill, const Buffer &target,
                       uint64_t targetBytes, const Buffer &commands, uint64_t ibVa, size_t used)
{
    NativeAdrenoAbiStatus before{}, after{};
    if (!io.call(NativeAdrenoMethodGetStatus, nullptr, 0, &before, sizeof(before))) return Completion::Failed;
    auto *data = reinterpret_cast<volatile uint32_t *>(target.cpu);
    const size_t first = fill.offset / sizeof(uint32_t);
    const size_t end = first + fill.bytes / sizeof(uint32_t);
    const size_t start = first ? first - 1 : first;
    const size_t limit = end + (end < targetBytes / sizeof(uint32_t));
    for (size_t i = start; i < limit; ++i) data[i] = ~fill.value;

    // NativeAdrenoABI.h: submit queue zero and the used bytes, not the rounded mapping.
    NativeAdrenoAbiSubmit request{};
    request.buffer_count = 1;
    request.buffers[0] = {commands.handle, ibVa, used};
    NativeAdrenoAbiSubmitReply reply{};
    drainWrites();
    if (!io.call(NativeAdrenoMethodSubmit, &request, sizeof(request), &reply, sizeof(reply)) ||
        !reply.fence || reply.fence > UINT32_MAX) {
        std::fprintf(stderr, "A830 submit failed or did not return a valid fence; closing client\n");
        return Completion::Uncertain;
    }
    // Same bounded user-client wait as board/tests/test_gpu_fault_tier_recovery.cpp: FenceDeadlineNs.
    NativeAdrenoAbiWaitFence wait{reply.fence, 2'000'000'000};
    if (!io.call(NativeAdrenoMethodWaitFence, &wait, sizeof(wait), nullptr, 0)) {
        std::fprintf(stderr, "A830 fence %u not confirmed; closing client\n", uint32_t(reply.fence));
        return Completion::Uncertain;
    }
    drainWrites();
    if (!io.call(NativeAdrenoMethodGetStatus, nullptr, 0, &after, sizeof(after)) ||
        before.faults != after.faults || before.suspends != after.suspends) {
        std::fprintf(stderr, "A830 status unavailable or changed during submission\n");
        return Completion::Failed;
    }
    for (size_t i = start; i < limit; ++i) {
        const uint32_t expected = i >= first && i < end ? fill.value : ~fill.value;
        if (data[i] != expected) {
            std::fprintf(stderr, "A830 readback mismatch at word %zu\n", i);
            return Completion::Failed;
        }
    }
    std::printf("A830 fence %u completed; verified %zu GPU-written words, %zu guards; status unchanged\n",
                uint32_t(reply.fence), end - first, limit - end + first - start);
    return Completion::Verified;
}

// One fresh connection, two disjoint mappings. The caller always closes the session.
template<class IO>
bool stage(IO &io, const Adreno830Fill &fill, bool execute)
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
        drainWrites();
        ok = *word == ~fill.value && std::memcmp(stream, ib.words().data(), used) == 0;
        if (ok && execute) {
            const auto result = executeFill(io, fill, target, targetBytes, commands, info.va_start + targetBytes, used);
            // The IB references the target indirectly. Until the fence is known complete,
            // only clientClose -> releaseAll (NativeAdrenoUserClient.cpp:320) drains both.
            if (result == Completion::Uncertain) return false;
            ok = result == Completion::Verified;
        }
    }
    const bool freedCommands = commands.release(io);
    const bool freedTarget = target.release(io);
    return ok && freedCommands && freedTarget;
}
} // namespace adreno830
