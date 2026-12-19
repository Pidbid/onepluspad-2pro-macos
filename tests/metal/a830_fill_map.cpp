// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "Adreno830Map.h"
#include <cassert>
#include <fstream>

namespace {
enum Failure { None, Version, Chip, NoClientIova, Limit, SmallWindow, Wrap, Allocate, WrongVa, NoToken,
               ShortLease, ShortMap, Unmap, DropLease, Free, Refused, ZeroFence, Timeout, Lost,
               Suspended, NoWrite, Partial, Underrun, Overrun };

// Model only the kernel boundary. Require each successful lease to outlive its
// CPU mapping and every GPU mapping to stay within the same client's aperture.
struct Session {
    Failure fault;
    static constexpr uint64_t base = 0x200000000ULL;
    uint32_t dst[3072]{}, ib[2048]{};
    unsigned live = 0, calls = 0;
    bool submitted = false, waited = false;
    size_t targetBytes = sizeof(dst), streamBytes = sizeof(ib), used = 0;
    bool mapped[2]{}, leased[2]{}, view[2]{};

    bool call(uint32_t method, const void *in, size_t n, void *out, size_t bytes)
    {
        ++calls;
        switch (method) {
        case NativeAdrenoMethodQuery: {
            assert(!in && !n && bytes == sizeof(NativeAdrenoAbiParams));
            auto &p = *static_cast<NativeAdrenoAbiParams *>(out);
            p.abi_version = fault == Version ? 1 : NativeAdrenoAbiVersion;
            p.max_bo_bytes = fault == Limit ? sizeof(dst) - 1 : sizeof(dst);
            return true;
        }
        case NativeAdrenoMethodGetDeviceInfo: {
            assert(!in && !n && bytes == sizeof(NativeAdrenoAbiDeviceInfo));
            auto &d = *static_cast<NativeAdrenoAbiDeviceInfo *>(out);
            d.chip_id = fault == Chip ? 0 : SM8750_GPU_CHIP_ID;
            if (fault != NoClientIova) d.flags = NativeAdrenoDeviceClientIova;
            d.va_start = fault == Wrap ? UINT64_MAX - 4095 : base;
            d.va_size = sizeof(dst) + sizeof(ib) - (fault == SmallWindow);
            return true;
        }
        case NativeAdrenoMethodBoAlloc: {
            assert(n == sizeof(NativeAdrenoAbiBoAlloc) && bytes == sizeof(NativeAdrenoAbiBoAllocReply));
            const auto &a = *static_cast<const NativeAdrenoAbiBoAlloc *>(in);
            assert(live < 2 && a.bytes == (live ? streamBytes : targetBytes) && !a.contiguous && a.align_log2 == 12);
            if (live && fault == Allocate) return false;
            static_cast<NativeAdrenoAbiBoAllocReply *>(out)->handle = ++live;
            return true;
        }
        case NativeAdrenoMethodBoMap: {
            assert(n == sizeof(NativeAdrenoAbiBoMap) && bytes == sizeof(NativeAdrenoAbiBoMapReply));
            const auto &m = *static_cast<const NativeAdrenoAbiBoMap *>(in);
            assert(m.handle == live && m.permissions == (live == 1 ? 3u : 1u));
            assert(m.iova == (live == 1 ? base : base + targetBytes) && m.shareability == 2 && !m.writeback && !m.reserved);
            mapped[live - 1] = true;
            static_cast<NativeAdrenoAbiBoMapReply *>(out)->iova = m.iova + (fault == WrongVa);
            return true;
        }
        case NativeAdrenoMethodBoCpuMap: {
            assert(n == sizeof(NativeAdrenoAbiBoCpuMap) && bytes == sizeof(NativeAdrenoAbiBoCpuMapReply));
            assert(static_cast<const NativeAdrenoAbiBoCpuMap *>(in)->handle == live && mapped[live - 1]);
            leased[live - 1] = true;
            auto &l = *static_cast<NativeAdrenoAbiBoCpuMapReply *>(out);
            l.token = fault == NoToken ? 0 : live + 10;
            l.bytes = (live == 1 ? targetBytes : streamBytes) - (fault == ShortLease);
            return true;
        }
        case NativeAdrenoMethodBoCpuUnmap: {
            const auto &u = *static_cast<const NativeAdrenoAbiBoCpuUnmap *>(in);
            assert(n == sizeof(u) && !out && !bytes && u.token == u.handle + 10 && !u.reserved);
            assert(leased[u.handle - 1] && !view[u.handle - 1]);
            if (fault == DropLease && u.handle == 2) return false;
            leased[u.handle - 1] = false;
            return true;
        }
        case NativeAdrenoMethodBoFree: {
            const auto h = static_cast<const NativeAdrenoAbiBoFree *>(in)->handle;
            assert(n == sizeof(NativeAdrenoAbiBoFree) && !out && !bytes && !leased[h - 1] && !view[h - 1]);
            if (h == 2 && fault == Free) return false;
            mapped[h - 1] = false;
            --live;
            return true;
        }
        case NativeAdrenoMethodGetStatus: {
            assert(used && !in && !n && bytes == sizeof(NativeAdrenoAbiStatus));
            auto &status = *static_cast<NativeAdrenoAbiStatus *>(out);
            status.faults = waited && fault == Lost;
            status.suspends = waited && fault == Suspended;
            return true;
        }
        case NativeAdrenoMethodSubmit: {
            const auto &req = *static_cast<const NativeAdrenoAbiSubmit *>(in);
            assert(used && !submitted && view[0] && view[1]);
            assert(n == sizeof(req) && bytes == sizeof(NativeAdrenoAbiSubmitReply));
            assert(req.buffer_count == 1 && !req.queue && !req.reserved && !req.wait_fence);
            const auto &entry = req.buffers[0];
            assert(entry.handle == 2 && entry.iova == base + targetBytes && entry.bytes == used);
            submitted = true;
            if (fault == Refused) return false;
            static_cast<NativeAdrenoAbiSubmitReply *>(out)->fence = fault == ZeroFence ? 0 : 73;
            return true;
        }
        case NativeAdrenoMethodWaitFence: {
            const auto &w = *static_cast<const NativeAdrenoAbiWaitFence *>(in);
            assert(submitted && !waited && !out && !bytes && n == sizeof(w));
            assert(w.fence == 73 && w.timeout_ns == 2'000'000'000);
            if (fault == Timeout) return false;
            waited = true;
            // The fixture supplies only CPU-visible completion effects, not a GPU.
            const size_t start = targetBytes == 4096 ? 0 : 1024;
            const size_t end = start ? 2049 : 1024;
            for (size_t i = start; i < end; ++i) {
                assert(dst[i] == ~0x1234abcdu);
                if (fault != NoWrite && (fault != Partial || i != end - 1)) dst[i] = 0x1234abcd;
            }
            if (fault == Underrun) dst[start - 1] = 0x1234abcd;
            if (fault == Overrun) dst[end] = 0x1234abcd;
            return true;
        }
        default: std::abort();
        }
    }

    bool map(uint32_t t, uint64_t &cpu, uint64_t &bytes)
    {
        assert(t == live + 10 && leased[live - 1]);
        view[live - 1] = true;
        cpu = uintptr_t(live == 1 ? dst : ib);
        bytes = live == 1 ? targetBytes : streamBytes - (fault == ShortMap);
        return true;
    }

    bool unmap(uint32_t t, uint64_t cpu)
    {
        assert(!submitted || waited);
        assert(view[t - 11] && cpu == uintptr_t(t == 11 ? dst : ib));
        if (fault == Unmap && t == 12) return false;
        view[t - 11] = false;
        return true;
    }
};
}

int main(int argc, char **argv)
{
    assert(argc == 3);
    Adreno830Fill fill;
    assert(fill.read(argv[1]));
    for (auto fault : {None, Version, Chip, NoClientIova, Limit, SmallWindow, Wrap, Allocate, WrongVa, NoToken,
                       ShortLease, ShortMap, Unmap, DropLease, Free}) {
        Session s{fault};
        assert(adreno830::stage(s, fill, false) == (fault == None));
        if (fault >= Version && fault <= Wrap) assert(s.calls <= 2);
        assert(s.live == unsigned(fault == NoToken || fault == Unmap || fault == DropLease || fault == Free));
        assert(s.view[1] == (fault == Unmap));
        assert(s.leased[1] == (fault == DropLease || fault == Unmap));
        if (fault == ShortMap) assert(!s.ib[0] && !s.dst[1024]);
        if (fault == None) {
            assert(!s.dst[1023] && s.dst[1024] == ~0x1234abcdu && !s.dst[1025]);
            std::ofstream file(argv[2], std::ios::binary);
            file.write(reinterpret_cast<char *>(s.ib), fill.ibWords * sizeof(uint32_t));
            assert(file.good());
        }
    }
    std::puts("A830 mapping: relocated fill and 14 contract failures passed");
    for (auto fault : {None, Refused, ZeroFence, Timeout, Lost, Suspended, NoWrite, Partial, Underrun, Overrun}) {
        Session s{fault};
        s.used = fill.ibWords * sizeof(uint32_t);
        assert(adreno830::stage(s, fill, true) == (fault == None));
        const bool uncertain = fault == Refused || fault == ZeroFence || fault == Timeout;
        assert(s.submitted && s.live == (uncertain ? 2u : 0u));
    }
    Session page{None};
    fill.offset = 0;
    fill.bytes = 4096;
    fill.ibWords = 1028;
    page.targetBytes = 4096;
    page.used = fill.ibWords * sizeof(uint32_t);
    assert(adreno830::stage(page, fill, true) && !page.live && page.waited);
    assert(!page.dst[1024]);
}
