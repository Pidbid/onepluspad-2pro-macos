// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "Adreno830Batch.h"
#include "Adreno830Blit.h"
#include "Adreno830Compute.h"
#include "Adreno830Draw.h"
#include "NativeAdrenoABI.h"
#include <algorithm>
#include <cstring>
#include <memory>

namespace adreno830 {
namespace {
using IB = nm::pm4_a830::A830IbBuilder;

// nm_v2_batch_commit holds the planner's leases until the returned kernel fence.
// The kernel accepts an ordered list of IBs on one ring, not independent jobs.
struct Segments {
    const NmPm4EmitConfig &cfg;
    std::vector<NmIbSegmentDesc> list;
    uint32_t start = 0, safeEnd = 0;

    NmEmitStatus checkpoint(uint32_t end)
    {
        if (end - start > cfg.max_dwords_per_ib) {
            if (safeEnd == start || end - safeEnd > cfg.max_dwords_per_ib)
                return NM_EMIT_ERR_UNSPLITTABLE_PASS;
            if (list.size() + 1 >= cfg.max_segments) return NM_EMIT_ERR_SEGMENT_LIMIT_EXCEEDED;
            list.push_back({uint32_t(list.size()), start, safeEnd - start, 0, 0, 0, 0, 0});
            start = safeEnd;
        }
        safeEnd = end;
        return NM_EMIT_OK;
    }
};

NmEmitStatus sync(IB &ib, const NmCommandRecord &cmd, const NmResourceDescriptor *table)
{
    if (cmd.payload_bytes) return NM_EMIT_ERR_INVALID_ARGUMENT;
    const auto &a = cmd.inline_args;
    if (cmd.opcode == NM_CMD_PRESENT_SCANOUT) return ib.emit_barrier(true, false, true);
    if (cmd.opcode == NM_CMD_BARRIER) {
        const bool flush = cmd.flags & NM_CMD_FLAG_REQUIRES_CACHE_FLUSH;
        const bool invalidate = cmd.flags & NM_CMD_FLAG_REQUIRES_CACHE_INVALIDATE;
        const auto status = ib.emit_barrier(flush, invalidate, flush || invalidate);
        // Piano A830 feedback flush: wait for the ME after CCU clean,
        // UCHE invalidate, blit clean, memory writes and idle.
        if (status == NM_EMIT_OK && cmd.pass_id && flush && invalidate)
            return ib.emit_pkt7(CP_WAIT_FOR_ME, nullptr, 0);
        return status;
    }
    const bool timestamp = cmd.opcode == NM_CMD_WRITE_TIMESTAMP;
    const bool wait = cmd.opcode == NM_CMD_WAIT_FENCE;
    const uint64_t va = a[0];
    if ((va & 7) || cmd.resource_count != unsigned(va != 0) || (timestamp && !va))
        return NM_EMIT_ERR_INVALID_ARGUMENT;
    if (va) {
        const auto &r = table[cmd.resource_start];
        const auto &addr = r.gpu_addr;
        // metal-plan/sync.rs: ACCESS_READ for wait, ACCESS_WRITE for signal/timestamp.
        if (!(r.visibility.gpu_access_mask & (wait ? 1 : 2)) || !addr.va || va < addr.va ||
            addr.size_bytes < sizeof(uint64_t) || va - addr.va > addr.size_bytes - sizeof(uint64_t))
            return NM_EMIT_ERR_BOUNDS_OVERFLOW;
    }
    if (timestamp) return ib.emit_timestamp_write(va);
    if (wait && a[2]) {
        // CP_WAIT_REG_MEM is 32-bit. Do not silently truncate a 64-bit event.
        if (!va || a[2] != 1 || a[1] > UINT32_MAX) return NM_EMIT_ERR_UNSUPPORTED_FEATURE;
        const uint32_t poll[] = {CP_WAIT_REG_MEM_0_FUNCTION(WRITE_GE) | CP_WAIT_REG_MEM_0_POLL(POLL_MEMORY),
            uint32_t(va), uint32_t(va >> 32), uint32_t(a[1]), UINT32_MAX, 16}; // emitter.cpp:3238
        const auto st = ib.emit_pkt7(CP_WAIT_REG_MEM, poll, 6);
        if (st != NM_EMIT_OK) return st;
    }
    auto st = ib.emit_barrier(true, true, true);
    if (st != NM_EMIT_OK) return st;
    if (wait) return ib.emit_pkt7(CP_WAIT_FOR_ME, nullptr, 0);
    if (!va) return NM_EMIT_OK;
    const uint32_t words[] = {uint32_t(va), uint32_t(va >> 32), uint32_t(a[1]), uint32_t(a[1] >> 32)};
    st = ib.emit_pkt7(CP_MEM_WRITE, words, 4);
    return st == NM_EMIT_OK ? ib.emit_pkt7(CP_WAIT_MEM_WRITES, nullptr, 0) : st;
}

struct Batch {
    DrawState graphics{};
    ComputeState cs{};

    NmEmitStatus emit(IB &ib, const NmCommandRecord &cmd, const uint8_t *data,
                      const NmResourceDescriptor *table, uint32_t count)
    {
        const auto op = cmd.opcode;
        if (op != NM_CMD_BEGIN_PASS && cmd.pass_id != graphics.passId) return NM_EMIT_ERR_INVALID_ARGUMENT;
        if (op == NM_CMD_NOP) {
            const uint32_t zero = 0;
            return ib.emit_pkt7(CP_NOP, &zero, 1);
        }
        if ((op >= NM_CMD_BARRIER && op <= NM_CMD_SIGNAL_FENCE) || op == NM_CMD_PRESENT_SCANOUT)
            return sync(ib, cmd, table);
        // Planner stage 5 is compute; stages 0 and 4 carry vertex/fragment constants.
        const bool computeData = (op == NM_CMD_SET_SHADER_UBO || op == NM_CMD_SET_GRAPHICS_CONSTANTS)
                                  && cmd.inline_args[0] == 5;
        if (computeData || (op >= NM_CMD_BIND_COMPUTE_PIPELINE && op <= NM_CMD_SET_COMPUTE_BINDLESS)) {
            if (graphics.passId) return NM_EMIT_ERR_INVALID_ARGUMENT;
            return compute(cs, ib, cmd, data, table, count);
        }
        if (op >= NM_CMD_BLIT_FILL_BUFFER && op <= NM_CMD_BLIT_GENERATE_MIPMAPS) {
            if (graphics.passId) return NM_EMIT_ERR_INVALID_ARGUMENT;
            return blit(ib, cmd, data, table, count);
        }
        return draw(graphics, ib, cmd, data, table, count);
    }
};

NmEmitStatus encode(const uint8_t *bytes, size_t size, uint64_t generation,
                    const NmPm4EmitConfig &cfg, NmPm4SegmentedResult &out)
{
    auto st = nm_command_batch_validate(bytes, size, generation);
    if (st != NM_EMIT_OK) return st;
    NmCommandBatchHeader h;
    std::memcpy(&h, bytes, sizeof(h));
    if (!generation || h.backend_kind != NM_BACKEND_XNU_ADRENO || h.feature_bits || h.fence_count)
        return NM_EMIT_ERR_UNSUPPORTED_FEATURE;
    // NativeAdrenoSubmit.cpp:13-16, CP_INDIRECT_BUFFER.IB_SIZE is 20 bits.
    if (!cfg.max_dwords_per_ib || cfg.max_dwords_per_ib > 0xfffff || !cfg.max_segments ||
        cfg.max_segments > NativeAdrenoAbiMaxBuffers) return NM_EMIT_ERR_INVALID_ARGUMENT;
    if (h.resource_count > cfg.max_bo_refs_per_ib || h.reloc_count > cfg.max_relocs_per_ib)
        return NM_EMIT_ERR_OUT_OF_CAPACITY;
    if (!h.command_count) return NM_EMIT_OK;

    // Batch data is byte storage, not necessarily aligned for C++ object loads.
    std::vector<NmResourceDescriptor> resources(h.resource_count);
    if (h.resources_bytes) std::memcpy(resources.data(), bytes + h.resources_offset, h.resources_bytes);
    IB ib(cfg.max_dwords_per_ib * cfg.max_segments);
    Segments segments{cfg, {}};
    Batch pipeline;
    st = ib.emit_ib1_preamble();
    if (st != NM_EMIT_OK) return st;
    NmCommandRecord cmd{};
    for (uint32_t i = 0; i < h.command_count; ++i) {
        std::memcpy(&cmd, bytes + h.commands_offset + i * sizeof(cmd), sizeof(cmd));
        const uint8_t *payload = cmd.payload_bytes ? bytes + h.payload_offset + cmd.payload_offset : nullptr;
        st = pipeline.emit(ib, cmd, payload, resources.data(), h.resource_count);
        if (st != NM_EMIT_OK) return st;
        if (!pipeline.graphics.passId && (cmd.flags & NM_CMD_FLAG_SAFE_SPLIT_POINT)) {
            st = segments.checkpoint(ib.word_count());
            if (st != NM_EMIT_OK) return st;
        }
    }
    if (pipeline.graphics.passId) return NM_EMIT_ERR_INVALID_ARGUMENT;
    // END_PASS already finishes both GMEM and sysmem with this full barrier.
    if (cmd.opcode != NM_CMD_END_PASS) {
        st = ib.emit_barrier(true, true, true);
        if (st != NM_EMIT_OK) return st;
    }
    st = segments.checkpoint(ib.word_count());
    if (st != NM_EMIT_OK) return st;
    const auto start = segments.start;
    auto &list = segments.list;
    list.push_back({uint32_t(list.size()), start, ib.word_count() - start, 0, 0, 0, 0, 0});
    auto words = std::make_unique_for_overwrite<uint32_t[]>(ib.word_count());
    auto slices = std::make_unique_for_overwrite<NmIbSegmentDesc[]>(list.size());
    std::copy(ib.words().begin(), ib.words().end(), words.get());
    std::copy(list.begin(), list.end(), slices.get());
    out.word_count = ib.word_count();
    out.segment_count = uint32_t(list.size());
    out.words = words.release();
    out.segments = slices.release();
    return NM_EMIT_OK;
}
} // namespace
} // namespace adreno830

extern "C" NmEmitStatus nm_pm4_a830_emit_batch_inprocess(const uint8_t *bytes, size_t size,
    uint64_t generation, const NmPm4EmitConfig *config, NmPm4SegmentedResult *out)
{
    if (!out) return NM_EMIT_ERR_INVALID_ARGUMENT;
    *out = {};
    if (!config) return NM_EMIT_ERR_INVALID_ARGUMENT;
    try {
        return adreno830::encode(bytes, size, generation, *config, *out);
    } catch (const std::bad_alloc &) {
        return NM_EMIT_ERR_OUT_OF_CAPACITY;
    }
}

extern "C" void nm_pm4_a830_result_free(NmPm4SegmentedResult *result)
{
    if (!result) return;
    delete[] result->words;
    delete[] result->segments;
    *result = {};
}
