// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "Adreno830Compute.h"

#include <algorithm>
#include <cstring>
#include <span>

namespace adreno830 {
namespace {
using nm::pm4_a830::A830IbBuilder;
using Resources = std::span<const NmResourceDescriptor>;
constexpr uint32_t disabled = 0xfc;
constexpr uint32_t computeStage = 5; // CommandPlan stage index, not SB6_CS_SHADER (13)
constexpr uint32_t forceLinear = 1u << 20;
constexpr uint32_t roundRobin = 1u << 21;

// rust/metal-plan/src/batch_builder.rs: ComputePipelineReflectionPayload, repr(C).
struct Reflection {
    uint32_t blocks, sharedBytes, threadMode, flags;
    uint32_t localId, linearId, groupId, groupSize, groupOffset;
    uint32_t tileWidth, tileHeight, counts;
    uint64_t privateVa;
    uint32_t perItem, stackSize, perSp, stackOffset;
};
static_assert(sizeof(Reflection) == 72 && offsetof(Reflection, privateVa) == 48);

bool contains(const NmResourceDescriptor &r, uint64_t va, uint64_t bytes) {
    const auto &a = r.gpu_addr;
    constexpr uint64_t limit = 1ull << 49;
    return a.va && a.va <= va && va < limit && bytes <= limit - va &&
           bytes <= a.size_bytes && va - a.va <= a.size_bytes - bytes;
}

bool bufferAt(Resources resources, uint64_t va, uint64_t bytes) {
    return std::any_of(resources.begin(), resources.end(), [&](const auto &r) {
        return r.token.kind == NM_RES_BUFFER && contains(r, va, bytes);
    });
}

NmEmitStatus checkPool(Resources resources, uint64_t va) {
    if (!va || (va & 4095)) return NM_EMIT_ERR_INVALID_ALIGNMENT;
    for (const auto &r : resources) {
        if ((r.token.kind == NM_RES_DESCRIPTOR_POOL || r.token.kind == NM_RES_BUFFER) &&
            contains(r, va, NM_A830_BINDLESS_DESC_BYTES)) return NM_EMIT_OK;
    }
    return NM_EMIT_ERR_BOUNDS_OVERFLOW;
}

NmEmitStatus bind(ComputeState &state, A830IbBuilder &ib, const NmCommandRecord &cmd,
                  const uint8_t *payload, Resources resources) {
    if (cmd.resource_count != 1) return NM_EMIT_ERR_INVALID_ARGUMENT;
    if (!cmd.payload_bytes) return NM_EMIT_ERR_UNSUPPORTED_FEATURE;
    if (cmd.payload_bytes != sizeof(Reflection)) return NM_EMIT_ERR_INVALID_ARGUMENT;
    Reflection r;
    std::memcpy(&r, payload, sizeof r);
    const auto &a = cmd.inline_args;
    const auto &shader = resources[cmd.resource_start];
    if (shader.token.kind != NM_RES_SHADER_BINARY && shader.token.kind != NM_RES_BUFFER)
        return NM_EMIT_ERR_INVALID_ARGUMENT;
    if (!a[0] || (a[0] & 31)) return NM_EMIT_ERR_INVALID_ALIGNMENT;
    if (!r.blocks || r.blocks > 0x0fffffff || !contains(shader, a[0], 128ull * r.blocks))
        return NM_EMIT_ERR_BOUNDS_OVERFLOW;
    if (a[1] > 512 || a[2] > 63 || a[3] > 63 || a[4] > 127 || r.sharedBytes > 32768 ||
        r.stackSize > 255 || r.tileWidth > 63 || r.tileHeight > 63)
        return NM_EMIT_ERR_INVALID_ARGUMENT;
    if (r.threadMode || (r.flags & ~(0xffu | forceLinear | roundRobin)) ||
        (r.counts & ~0x7f1fffu) || ((r.flags & forceLinear) && (r.flags & 0x40)))
        return NM_EMIT_ERR_UNSUPPORTED_FEATURE;
    // WIE writes physical shared GPRs, never c[] driver parameter offsets.
    auto shared = [](uint32_t id) { return id == disabled || (id >= 0xc0 && id < 0xe0); };
    auto local = [](uint32_t id) { return id == disabled || id < 0xc0; };
    if (!shared(r.groupId) || !shared(r.groupSize) || !shared(r.groupOffset) ||
        !local(r.localId) || !local(r.linearId)) return NM_EMIT_ERR_INVALID_ARGUMENT;

    const bool perWave = r.flags & 0x80;
    // QCTDD10982019: the wave layout addresses twice the normal per-SP space.
    const uint64_t perSp = uint64_t(r.perItem) * 4096 * (perWave ? 2 : 1);
    if ((r.perItem & 511) || (r.privateVa & 4095)) return NM_EMIT_ERR_INVALID_ALIGNMENT;
    if (r.perItem > (255u << 9) || perSp >= (1u << 30) || r.perSp != perSp ||
        r.stackOffset != perSp || bool(r.privateVa) != bool(perSp))
        return NM_EMIT_ERR_INVALID_ARGUMENT;
    if (perSp && !bufferAt(resources, r.privateVa, 6 * perSp)) return NM_EMIT_ERR_BOUNDS_OVERFLOW;

    const uint32_t len = std::max(4u, (uint32_t(a[1]) + 3) & ~3u);
    const auto mode = len > 256 ? CONSTLEN_512 : len > 192 ? CONSTLEN_256 :
                      len > 128 ? CONSTLEN_192 : CONSTLEN_128;
    const uint32_t sharedBlocks = r.sharedBytes <= 2048 ? 1 : (r.sharedBytes - 1) / 1024;
    // Gen8 tu6_emit_xs / tu6_emit_cs_config: THREAD128 in CS control and
    // WGE/WIE; the physical 64-lane wave is selected by SP_PS_WAVE_CNTL.
    const fd_reg_pair regs[] = {
        SP_UPDATE_CNTL(A8XX, .cs_state = true),
        A6XX_SP_CS_CONFIG(.bindless_tex = bool(r.flags & 2), .bindless_samp = bool(r.flags & 4),
                          .bindless_uav = bool(r.flags & 8), .bindless_ubo = bool(r.flags & 16),
                          .enabled = true, .ntex = r.counts & 255, .nsamp = (r.counts >> 8) & 31,
                          .nuav = r.counts >> 16),
        SP_CS_CONST_CONFIG(A8XX, .constlen = len, .enabled = true),
        A6XX_SP_CS_CNTL_0(.halfregfootprint = uint32_t(a[3]), .fullregfootprint = uint32_t(a[2]),
                          .branchstack = uint32_t(a[4]), .threadsize = THREAD128,
                          .computerrmodeen = bool(r.flags & roundRobin),
                          .earlypreamble = bool(r.flags & 1), .mergedregs = true),
        A6XX_SP_CS_INSTR_SIZE(.sp_cs_instr_size = r.blocks), A6XX_SP_CS_PROGRAM_COUNTER_OFFSET(.sp_cs_program_counter_offset = 0u),
        pack_A6XX_SP_CS_BASE({.qword = a[0]}),
        A6XX_SP_CS_PVT_MEM_PARAM(.memsizeperitem = r.perItem, .hwstacksizeperthread = r.stackSize),
        pack_A6XX_SP_CS_PVT_MEM_BASE({.qword = r.privateVa}),
        A6XX_SP_CS_PVT_MEM_SIZE(.totalpvtmemsize = r.perSp, .perwavememlayout = perWave),
        A6XX_SP_CS_PVT_MEM_STACK_OFFSET(.offset = r.stackOffset),
        SP_CS_VGS_CNTL(A8XX, .dword = 0),
        A6XX_SP_CS_CNTL_1(.shared_size = sharedBlocks, .constantrammode = mode),
        SP_PS_WAVE_CNTL(A8XX, .threadsize = THREAD64),
        A6XX_SP_CS_WIE_CNTL_0(.wgidconstid = r.groupId, .wgsizeconstid = r.groupSize,
                              .wgoffsetconstid = r.groupOffset, .localidregid = r.localId),
        SP_CS_WIE_CNTL_1(A8XX, .linearlocalidregid = r.linearId, .threadsize = THREAD128,
                         .workitemrastorder = (r.flags & forceLinear) ? WORKITEMRASTORDER_LINEAR
                                                                     : WORKITEMRASTORDER_TILED),
        SP_CS_HYSTERESIS(A8XX, .dword = 0),
    };
    uint32_t pairs[4 * std::size(regs)];
    uint32_t n = 0;
    for (const auto &reg : regs) {
        pairs[n++] = reg.reg;
        pairs[n++] = uint32_t(reg.value);
        if (reg.is_address) {
            pairs[n++] = reg.reg + 1;
            pairs[n++] = uint32_t(reg.value >> 32);
        }
    }
    const auto status = ib.emit_pkt7(CP_CONTEXT_REG_BUNCH, pairs, n);
    if (status == NM_EMIT_OK) {
        // CommandPlan defaults both tile fields to four. Explicit raster flags
        // opt into the supplied geometry; otherwise derive it at dispatch.
        state = {.bound = true, .constlen = len, .linearLocalId = r.linearId,
                 .tileWidth = r.tileWidth ? r.tileWidth : 4,
                 .tileHeight = ((r.flags & 0x60) || r.tileHeight != 4) ? r.tileHeight : 0};
    }
    return status;
}

uint32_t loadHeader(uint32_t dst, a6xx_state_type type, a6xx_state_src src, uint32_t count) {
    return uint32_t(CP_LOAD_STATE6_0(.dst_off = dst, .state_type = type, .state_src = src,
                                    .state_block = SB6_CS_SHADER, .num_unit = count).value);
}

NmEmitStatus constants(const ComputeState &state, A830IbBuilder &ib, uint64_t dst,
                       const uint8_t *data, uint32_t bytes) {
    if (dst >= state.constlen || bytes > (state.constlen - dst) * 16)
        return NM_EMIT_ERR_BOUNDS_OVERFLOW;
    // Keep the staging packet small even for a full 512-vec4 constant file.
    uint32_t packet[3 + 64];
    packet[1] = packet[2] = 0;
    while (bytes) {
        const uint32_t chunk = std::min(bytes, 256u);
        const uint32_t units = (chunk + 15) / 16;
        packet[0] = loadHeader(uint32_t(dst), ST6_CONSTANTS, SS6_DIRECT, units);
        std::memcpy(packet + 3, data, chunk);
        std::memset(reinterpret_cast<uint8_t *>(packet + 3) + chunk, 0, units * 16 - chunk);
        auto status = ib.emit_pkt7(CP_LOAD_STATE6_FRAG, packet, 3 + units * 4);
        if (status != NM_EMIT_OK) return status;
        dst += units;
        data += chunk;
        bytes -= chunk;
    }
    return NM_EMIT_OK;
}

NmEmitStatus ubo(ComputeState &state, A830IbBuilder &ib, const NmCommandRecord &cmd,
                 const NmResourceDescriptor &resource) {
    const auto &a = cmd.inline_args;
    if (a[1] >= std::size(state.uboBase) || !a[3] || a[3] > 0x7fffull * 16 || a[4] ||
        (resource.token.kind != NM_RES_BUFFER && resource.token.kind != NM_RES_SHADER_BINARY))
        return NM_EMIT_ERR_INVALID_ARGUMENT;
    if (!contains(resource, a[2], a[3])) return NM_EMIT_ERR_BOUNDS_OVERFLOW;
    uint32_t desc[16];
    auto status = nm_a830_pack_ubo_descriptor(a[2], a[3], desc);
    if (status != NM_EMIT_OK) return status;
    const uint32_t pkt[] = {loadHeader(uint32_t(a[1]), ST6_UBO, SS6_DIRECT, 1), 0, 0, desc[0], desc[1]};
    status = ib.emit_pkt7(CP_LOAD_STATE6_FRAG, pkt, 5);
    if (status == NM_EMIT_OK) state.uboBase[a[1]] = a[3] >= 16 ? a[2] : 0;
    return status;
}

NmEmitStatus indirectParams(A830IbBuilder &ib, uint64_t args, uint64_t scratch, uint32_t dst) {
    auto status = ib.emit_wfi();
    if (status != NM_EMIT_OK) return status;
    status = ib.emit_pkt7(CP_WAIT_FOR_ME, nullptr, 0);
    if (status != NM_EMIT_OK) return status;
    if (scratch) {
        status = ib.emit_copy_buffer(args, scratch, 12);
        if (status != NM_EMIT_OK) return status;
        // Preamble UBO already has work_dim and the remaining driver words.
        if (dst != disabled) {
            status = ib.emit_fill_buffer_u32(scratch + 12, 3, 1);
            if (status != NM_EMIT_OK) return status;
        }
        status = ib.emit_pkt7(CP_WAIT_MEM_WRITES, nullptr, 0);
        if (status != NM_EMIT_OK) return status;
        status = ib.emit_barrier(false, true, false);
        if (status != NM_EMIT_OK) return status;
    }
    if (dst == disabled) return NM_EMIT_OK;
    const uint64_t src = scratch ? scratch : args;
    const uint32_t pkt[] = {loadHeader(dst, ST6_CONSTANTS, SS6_INDIRECT, 1), uint32_t(src), uint32_t(src >> 32)};
    return ib.emit_pkt7(CP_LOAD_STATE6_FRAG, pkt, 3);
}

NmEmitStatus dispatch(const ComputeState &state, A830IbBuilder &ib, const NmCommandRecord &cmd,
                      const uint8_t *payload, Resources resources) {
    const auto &a = cmd.inline_args;
    const bool indirect = cmd.opcode == NM_CMD_DISPATCH_COMPUTE_INDIRECT;
    const uint64_t pool = indirect ? a[3] : a[4];
    const uint64_t xy = indirect ? a[1] : a[2];
    const uint32_t x = uint32_t(xy), y = uint32_t(xy >> 32), z = uint32_t(indirect ? a[2] : a[3]);
    if (!x || !y || !z || x > 1024 || y > 1024 || z > 64 || x * y * z > 1024 ||
        cmd.resource_count != uint32_t(indirect || pool)) return NM_EMIT_ERR_INVALID_ARGUMENT;
    const uint32_t gx = uint32_t(a[0]), gy = uint32_t(a[0] >> 32), gz = uint32_t(a[1]);
    const uint32_t dst = uint32_t(a[2] >> 32);
    // CommandPlan::dispatch_threads leaves the high word zero for full groups.
    // A marker distinguishes {1,1,1} (all encoded fields zero) from that case.
    const uint32_t tail = uint32_t(a[3] >> 32);
    const uint32_t tx = tail ? (tail & 1023) + 1 : x;
    const uint32_t ty = tail ? ((tail >> 10) & 1023) + 1 : y;
    const uint32_t tz = tail ? ((tail >> 20) & 1023) + 1 : z;
    if (!indirect) {
        if (!gx || !gy || !gz || a[1] > UINT32_MAX || tx > x || ty > y || tz > z ||
            (tail && (tail >> 30) != 2)) return NM_EMIT_ERR_INVALID_ARGUMENT;
        if (gx - 1 > (UINT32_MAX - tx) / x || gy - 1 > (UINT32_MAX - ty) / y ||
            gz - 1 > (UINT32_MAX - tz) / z) return NM_EMIT_ERR_BOUNDS_OVERFLOW;
    } else {
        const auto &args = resources[cmd.resource_start];
        const bool load = dst != disabled;
        if (args.token.kind != NM_RES_BUFFER || (load && dst >= state.constlen))
            return NM_EMIT_ERR_INVALID_ARGUMENT;
        if ((a[0] & 3) || (a[4] & 15) || (load && !a[4] && (a[0] & 15)))
            return NM_EMIT_ERR_INVALID_ALIGNMENT;
        if (!contains(args, a[0], load && !a[4] ? 16 : 12)) return NM_EMIT_ERR_BOUNDS_OVERFLOW;
        if (a[4]) {
            if (!bufferAt(resources, a[4], 16)) return NM_EMIT_ERR_BOUNDS_OVERFLOW;
            if (a[4] < a[0] + 12 && a[0] < a[4] + 16) return NM_EMIT_ERR_INVALID_ARGUMENT;
            if (!load && std::find(std::begin(state.uboBase), std::end(state.uboBase), a[4]) ==
                             std::end(state.uboBase)) return NM_EMIT_ERR_INVALID_ARGUMENT;
        }
    }
    if (pool) {
        const auto status = checkPool(indirect ? resources : resources.subspan(cmd.resource_start, 1), pool);
        if (status != NM_EMIT_OK) return status;
    }
    if (cmd.payload_bytes) {
        const auto status = constants(state, ib, 0, payload, cmd.payload_bytes);
        if (status != NM_EMIT_OK) return status;
    }
    if (pool) {
        const auto status = ib.emit_compute_bindless_base(0, pool);
        if (status != NM_EMIT_OK) return status;
    }
    const uint32_t height = state.tileHeight ? state.tileHeight :
                            y % 8 == 0 ? 3 : y % 4 == 0 ? 5 : y % 2 == 0 ? 9 : 17;
    auto status = ib.emit_reg32(SP_CS_WGE_CNTL(A8XX, .linearlocalidregid = state.linearLocalId,
        .threadsize = THREAD128, .workgrouprastorderzfirsten = true,
        .wgtilewidth = state.tileWidth, .wgtileheight = height));
    if (status != NM_EMIT_OK) return status;
    if (!indirect) {
        if (!tail) return ib.emit_compute_dispatch(gx, gy, gz, x, y, z);
        // Mesa tu_dispatch's unaligned path: exact global extents, full local
        // size in NDRANGE_0, last local size in NDRANGE_7, rounded CP groups.
        status = ib.emit_set_marker(RM6_COMPUTE);
        if (status != NM_EMIT_OK) return status;
        const auto nd = SP_CS_NDRANGE_0(A8XX, .kerneldim = 3, .localsizex = x - 1,
                                        .localsizey = y - 1, .localsizez = z - 1);
        const uint32_t grid[] = {uint32_t(nd.value), (gx - 1) * x + tx, 0,
                                 (gy - 1) * y + ty, 0, (gz - 1) * z + tz, 0};
        status = ib.emit_pkt4(nd.reg, grid, 7);
        if (status != NM_EMIT_OK) return status;
        status = ib.emit_reg32(SP_CS_NDRANGE_7(A8XX, .localsizex = tx - 1,
                                               .localsizey = ty - 1, .localsizez = tz - 1));
        if (status != NM_EMIT_OK) return status;
        const uint32_t exec[] = {0, gx, gy, gz};
        return ib.emit_pkt7(CP_EXEC_CS, exec, 4);
    }
    if (a[4] || dst != disabled) {
        status = indirectParams(ib, a[0], a[4], dst);
        if (status != NM_EMIT_OK) return status;
    }
    // CP_EXEC_CS_INDIRECT supplies the global dimensions; clear stale offsets
    // and set the last workgroup size separately (NDRANGE_7 is not adjacent).
    const uint32_t zero[6]{};
    status = ib.emit_pkt4(SP_CS_NDRANGE_1(A8XX, .globalsize_x = 0).reg, zero, 6);
    if (status != NM_EMIT_OK) return status;
    status = ib.emit_reg32(SP_CS_NDRANGE_7(A8XX, .localsizex = x - 1, .localsizey = y - 1, .localsizez = z - 1));
    if (status != NM_EMIT_OK) return status;
    return ib.emit_compute_dispatch_indirect(a[0], x, y, z);
}
} // namespace

NmEmitStatus compute(ComputeState &state, A830IbBuilder &ib, const NmCommandRecord &cmd,
                     const uint8_t *payload, const NmResourceDescriptor *resources, uint32_t resourceCount) {
    if ((cmd.payload_bytes && !payload) || (resourceCount && !resources)) return NM_EMIT_ERR_INVALID_ARGUMENT;
    if (cmd.resource_start > resourceCount || cmd.resource_count > resourceCount - cmd.resource_start)
        return NM_EMIT_ERR_BOUNDS_OVERFLOW;
    Resources table(resources, resourceCount);
    const auto &a = cmd.inline_args;
    switch (cmd.opcode) {
    case NM_CMD_BIND_COMPUTE_PIPELINE:
        return bind(state, ib, cmd, payload, table);
    case NM_CMD_SET_COMPUTE_BINDLESS: {
        if (cmd.resource_count != 1 || cmd.payload_bytes || a[0] >= 8 || a[2] || a[3] || a[4])
            return NM_EMIT_ERR_INVALID_ARGUMENT;
        const auto status = checkPool(table.subspan(cmd.resource_start, 1), a[1]);
        if (status != NM_EMIT_OK) return status;
        return ib.emit_compute_bindless_base(uint32_t(a[0]), a[1]);
    }
    case NM_CMD_SET_GRAPHICS_CONSTANTS:
        if (!state.bound || a[0] != computeStage || cmd.resource_count || !cmd.payload_bytes || a[2] || a[3] || a[4])
            return NM_EMIT_ERR_INVALID_ARGUMENT;
        return constants(state, ib, a[1], payload, cmd.payload_bytes);
    case NM_CMD_SET_SHADER_UBO:
        if (!state.bound || a[0] != computeStage || cmd.resource_count != 1 || cmd.payload_bytes)
            return NM_EMIT_ERR_INVALID_ARGUMENT;
        return ubo(state, ib, cmd, table[cmd.resource_start]);
    case NM_CMD_DISPATCH_COMPUTE:
    case NM_CMD_DISPATCH_COMPUTE_INDIRECT:
        if (!state.bound) return NM_EMIT_ERR_INVALID_ARGUMENT;
        return dispatch(state, ib, cmd, payload, table);
    default:
        return NM_EMIT_ERR_INVALID_COMMAND_OPCODE;
    }
}
} // namespace adreno830
