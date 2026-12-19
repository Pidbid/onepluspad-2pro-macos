// SPDX-License-Identifier: BSD-2-Clause-Patent
// Offline inspection of a frozen NativeMetal fill. No GPU mappings or submission.
#include "pm4_a830/pm4_a830.hpp"
#include <algorithm>
#include <bit>
#include <cstdio>
#include <cstring>
#include <fstream>

namespace {
using nm::pm4_a830::A830IbBuilder;
static_assert(std::endian::native == std::endian::little, "NativeMetal captures and IBs are little-endian");
constexpr uint32_t maxIbWords = 0xfffff; // NativeAdrenoSubmit.cpp:13-16, IB_SIZE[19:0]

NmEmitStatus encode(const std::vector<uint8_t> &batch, A830IbBuilder &ib)
{
    // command_batch.h:778-922: zero skips the live generation check, not the
    // resource generations, checked VA ranges, relocation offsets or CRC.
    auto status = nm_command_batch_validate(batch.data(), batch.size(), 0);
    if (status != NM_EMIT_OK)
        return status;
    NmCommandBatchHeader h;
    std::memcpy(&h, batch.data(), sizeof(h));
    // Only standalone fills from CommandPlan (batch_builder.rs:1448,1659,3437).
    // No pass, dependency or optional feature can be silently discarded.
    if (h.backend_kind != NM_BACKEND_XNU_ADRENO || h.feature_bits || h.command_count != 1 ||
        h.resource_count != 1 || h.reloc_count != 1 || h.fence_count || h.payload_bytes)
        return NM_EMIT_ERR_UNSUPPORTED_FEATURE;

    NmCommandRecord cmd;
    NmResourceDescriptor dst;
    NmRelocEntry reloc;
    std::memcpy(&cmd, batch.data() + h.commands_offset, sizeof(cmd));
    std::memcpy(&dst, batch.data() + h.resources_offset, sizeof(dst));
    std::memcpy(&reloc, batch.data() + h.relocs_offset, sizeof(reloc));
    if (cmd.opcode != NM_CMD_BLIT_FILL_BUFFER || cmd.flags != NM_CMD_FLAG_SAFE_SPLIT_POINT ||
        cmd.pass_id || cmd.resource_count != 1 || dst.token.kind != NM_RES_BUFFER)
        return NM_EMIT_ERR_UNSUPPORTED_FEATURE;

    // metal-plan/src/batch_builder.rs:3437-3483. The schema checks the relocation
    // against the resource, but not the command's inline VA or the end of the fill.
    constexpr uint32_t write = 1u << 1; // metal-plan/src/sync.rs:14 ACCESS_WRITE
    const auto &[va, bytes, value, unused3, unused4] = cmd.inline_args;
    if (reloc.access_flags != write || reloc.reserved || !(dst.visibility.gpu_access_mask & write) ||
        !dst.gpu_addr.va || va != reloc.expected_va || !bytes || value > UINT32_MAX || unused3 || unused4)
        return NM_EMIT_ERR_INVALID_ARGUMENT;
    if ((va | bytes) % sizeof(uint32_t))
        return NM_EMIT_ERR_INVALID_ALIGNMENT;
    if (bytes > dst.gpu_addr.size_bytes - reloc.offset_in_resource)
        return NM_EMIT_ERR_BOUNDS_OVERFLOW;

    // Elden pm4_a830.cpp:535 caps one write at 1024 data words. Each packet adds
    // a header and two address words. Reserve one final CP_WAIT_MEM_WRITES.
    constexpr uint64_t chunk = 1024;
    const uint64_t words = bytes / sizeof(uint32_t);
    if (words + 3 * ((words + chunk - 1) / chunk) + 1 > maxIbWords)
        return NM_EMIT_ERR_OUT_OF_CAPACITY;
    for (uint64_t i = 0; i < words; i += chunk) {
        status = ib.emit_fill_buffer_u32(va + i * sizeof(uint32_t), value, std::min(chunk, words - i));
        if (status != NM_EMIT_OK)
            return status;
    }
    return ib.emit_pkt7(CP_WAIT_MEM_WRITES, nullptr, 0); // A830SelfTest.cpp:68-76
}
} // namespace

int main(int argc, char **argv)
{
    if (argc != 2) {
        std::fprintf(stderr, "usage: erhai-a830-fill batch.bin > fill.ib\n");
        return 1;
    }
    std::ifstream input(argv[1], std::ios::binary | std::ios::ate);
    const auto size = input.tellg();
    if (size < std::streamoff(sizeof(NmCommandBatchHeader)) || size > NM_COMMAND_BATCH_MAX_BYTES) {
        std::fprintf(stderr, "unreadable batch or invalid NativeMetal file size\n");
        return 1;
    }
    std::vector<uint8_t> batch(static_cast<size_t>(size));
    if (!input.seekg(0).read(reinterpret_cast<char *>(batch.data()), size)) {
        std::fprintf(stderr, "cannot read complete NativeMetal batch\n");
        return 1;
    }
    A830IbBuilder ib(maxIbWords);
    const auto status = encode(batch, ib);
    if (status != NM_EMIT_OK) {
        const char *reason = "invalid NativeMetal batch";
        switch (status) {
        case NM_EMIT_ERR_UNSUPPORTED_FEATURE: reason = "expected a standalone XNU buffer fill"; break;
        case NM_EMIT_ERR_CHECKSUM_MISMATCH: reason = "batch CRC mismatch"; break;
        case NM_EMIT_ERR_INVALID_ARGUMENT: reason = "invalid arguments or write target"; break;
        case NM_EMIT_ERR_INVALID_ALIGNMENT: reason = "unaligned fill"; break;
        case NM_EMIT_ERR_BOUNDS_OVERFLOW: reason = "range outside batch or resource"; break;
        case NM_EMIT_ERR_OUT_OF_CAPACITY: reason = "fill exceeds one IB"; break;
        default: break;
        }
        std::fprintf(stderr, "%s (NmEmitStatus %d)\n", reason, int(status));
        return 1;
    }
    if (std::fwrite(ib.words().data(), sizeof(uint32_t), ib.word_count(), stdout) != ib.word_count() ||
        std::fflush(stdout) != 0) {
        std::perror("cannot write A830 IB");
        return 1;
    }
    return 0;
}
