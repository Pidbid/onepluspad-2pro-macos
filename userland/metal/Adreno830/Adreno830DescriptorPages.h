// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "pm4_a830/descriptors_a830.h"
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

namespace adreno830 {
// A descriptor arena is private to the encoder and read-only on the GPU.
// Its tracking data follows the BO through fence retirement, not the current
// table layout: a recycled argument table may become five ordinary tables.
class DescriptorPages {
    static constexpr size_t slotBytes = NM_A830_BINDLESS_DESC_BYTES;
    static constexpr size_t pageBytes = 4096;
    static_assert(pageBytes == 64 * slotBytes);
    static_assert(NM_A830_BINDLESS_TABLE_BYTES % pageBytes == 0);
    static_assert(NM_A830_BINDLESS_ARGBUF_TABLE_BYTES % pageBytes == 0);
    std::vector<uint64_t> dirty;

public:
    // Called on exclusive checkout, before assigning non-overlapping slices.
    void prepare(size_t bytes) {
        if (dirty.empty()) dirty.assign(bytes / pageBytes, UINT64_MAX);
    }

    void clear(uint8_t *base, size_t offset, size_t bytes) {
        for (size_t page = offset; page < offset + bytes; page += pageBytes) {
            auto &mask = dirty[page / pageBytes];
            if (mask == UINT64_MAX) {
                std::memset(base + page, 0, pageBytes);
            } else {
                for (auto bits = mask; bits; bits &= bits - 1)
                    std::memset(base + page + __builtin_ctzll(bits) * slotBytes, 0, slotBytes);
            }
            mask = 0;
        }
    }

    uint32_t *writeSlot(uint8_t *base, size_t offset, uint32_t slot) {
        const size_t pos = offset + size_t(slot) * slotBytes;
        // Oversized standalone allocations are always fully zeroed, not sliced.
        if (!dirty.empty()) dirty[pos / pageBytes] |= uint64_t(1) << (slot % 64);
        return reinterpret_cast<uint32_t *>(base + pos);
    }
};
} // namespace adreno830
