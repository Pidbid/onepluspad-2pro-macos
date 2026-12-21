// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "Adreno830Draw.h"
#include "Adreno830DescriptorPages.h"
#include <algorithm>
#include <cassert>
#include <cstdio>
#include <cstring>
#include <limits>
#include <map>
#include <vector>
using namespace adreno830;
using nm::pm4_a830::A830IbBuilder;

struct Stream {
    std::map<unsigned, unsigned> regs;
    std::vector<std::vector<uint32_t>> draws;
    std::vector<std::vector<uint32_t>> geomLoads;
    std::vector<unsigned> events;
    unsigned drains = 0;
    bool clearPending = false;
    unsigned packets = 0;
    explicit Stream(const A830IbBuilder &ib, size_t first = 0) {
        const auto &words = ib.words();
        for (size_t k = first; k < words.size(); ++packets) {
            const auto h = words[k++];
            assert(pkt_is_type4(h) || pkt_is_type7(h));
            const unsigned n = pkt_is_type4(h) ? type4_pkt_size(h) : type7_pkt_size(h);
            assert(k + n <= words.size());
            const auto *w = words.data() + k;
            if (pkt_is_type4(h)) {
                for (unsigned i = 0; i < n; ++i) regs[type4_pkt_offset(h) + i] = w[i];
            } else if (cp_type7_opcode(h) == CP_CONTEXT_REG_BUNCH) {
                assert(!(n & 1));
                for (unsigned i = 0; i < n; i += 2) regs[w[i]] = w[i + 1];
            } else if (cp_type7_opcode(h) == CP_LOAD_STATE6_GEOM) {
                geomLoads.emplace_back(w, w + n);
                events.push_back(CP_LOAD_STATE6_GEOM);
            } else if (cp_type7_opcode(h) == CP_DRAW_INDX_OFFSET || cp_type7_opcode(h) == CP_DRAW_INDIRECT_MULTI) {
                assert(!clearPending);
                draws.emplace_back(w, w + n);
                events.push_back(CP_DRAW_INDX_OFFSET);
            } else if (cp_type7_opcode(h) == CP_EVENT_WRITE7 && (w[0] & 255) == CCU_RESOLVE) {
                events.push_back(CCU_RESOLVE);
            } else if (cp_type7_opcode(h) == CP_BLIT) {
                events.push_back(CP_BLIT);
                clearPending = true;
            } else if (cp_type7_opcode(h) == CP_WAIT_MEM_WRITES) {
                clearPending = false;
                ++drains;
            }
            k += n;
        }
    }
};

struct Scene {
    DrawState state;
    A830IbBuilder ib;
    NmResourceDescriptor res[6]{};
    NmRenderPassBeginPayload pass{};
    NmRenderPipelinePayload p{};
    Scene() {
        assert(ib.emit_ib1_preamble() == NM_EMIT_OK);
        for (unsigned i = 0; i < 6; ++i) {
            res[i].token.kind = i == 0 ? NM_RES_TEXTURE_2D : i < 3 ? NM_RES_SHADER_BINARY : NM_RES_BUFFER;
            res[i].gpu_addr.va = 0x123400000ull + i * 0x20000;
            res[i].gpu_addr.size_bytes = 0x10000;
            res[i].visibility.gpu_access_mask = 3;
        }
        res[0].width = res[0].height = 128;
        res[0].stride_bytes = 512;
        res[0].pixel_format = NM_FMT_BGRA8_UNORM;
        res[0].visibility.capability_flags = NM_VIS_GMEM_APPROVED_BY_BACKEND;
        pass.color_count = pass.sample_count = pass.reserved = 1;
        pass.render_width = pass.render_height = 128;
        pass.colors[0] = {.va = res[0].gpu_addr.va, .size_bytes = 65536, .width = 128, .height = 128,
            .stride_bytes = 512, .array_pitch_bytes = 65536, .pixel_format = NM_FMT_BGRA8_UNORM,
            .load_action = NM_LOAD_ACTION_CLEAR, .store_action = NM_STORE_ACTION_STORE,
            .clear_value = {fui(1.f), fui(0.5f), 0, fui(1.f)}, .sample_count = 1};
        p.vs_va = res[1].gpu_addr.va;
        p.fs_va = res[2].gpu_addr.va;
        p.vs_instrlen = p.fs_instrlen = 1;
        p.vs_full_regs = 2;
        p.fs_full_regs = 1;
        p.vs_constlen_vec4s = 8;
        p.fs_constlen_vec4s = 4;
        p.vpc_stride = 4;
        p.vs_out_count = p.sample_count = 1;
        p.vs_out_reg[0] = 0xf04;
        p.psize_loc = 255;
        p.vfd_instance_regid = p.ps_ij_persp_pixel_regid = 0xfc;
        p.color_write_mask = 15;
        p.mrt0_format = NM_FMT_BGRA8_UNORM;
    }
    NmEmitStatus run(uint16_t op, const void *data = nullptr, uint32_t bytes = 0,
                     std::initializer_list<uint64_t> args = {}, unsigned ref = 0) {
        NmCommandRecord c{.opcode = op, .pass_id = 1, .resource_start = ref, .resource_count = unsigned(ref != 0), .payload_bytes = bytes};
        std::copy(args.begin(), args.end(), c.inline_args);
        uint8_t payload[1025];
        if (data) std::memcpy(payload + 1, data, bytes);
        return draw(state, ib, c, data ? payload + 1 : nullptr, res, 6);
    }
    void start() { assert(run(1, &pass, sizeof pass) == NM_EMIT_OK); }
    void bind() { assert(run(42, &p, sizeof p) == NM_EMIT_OK); }
    void triangle() { assert(run(40, nullptr, 0, {3, 3ull << 32, 1}) == NM_EMIT_OK); }
    void end() { assert(run(2) == NM_EMIT_OK && !state.passId); }
};

static void feedbackBarriers() {
    A830IbBuilder full;
    assert(full.emit_barrier(true, true, true) == NM_EMIT_OK);
    assert(full.emit_pkt7(CP_WAIT_FOR_ME, nullptr, 0) == NM_EMIT_OK);
    for (bool tile : {false, true}) {
        Scene scene;
        if (tile) scene.pass.render_mode = NM_RENDER_MODE_GMEM;
        scene.start();
        NmCommandRecord cmd{.opcode = NM_CMD_BARRIER,
            .flags = NM_CMD_FLAG_REQUIRES_CACHE_FLUSH | NM_CMD_FLAG_REQUIRES_CACHE_INVALIDATE, .pass_id = 1};
        for (unsigned kind = 0; kind < 3; ++kind) {
            cmd.inline_args[0] = kind == 1 ? 1 : 0;
            cmd.inline_args[1] = kind == 1 ? 2 : 0;
            cmd.inline_args[4] = kind == 2;
            size_t i = scene.ib.word_count();
            assert(draw(scene.state, scene.ib, cmd, nullptr, nullptr, 0) == NM_EMIT_OK);
            const auto &words = scene.ib.words();
            if (tile || kind != 2) {
                assert(std::equal(full.words().begin(), full.words().end(), words.begin() + i, words.end()));
                continue;
            }
            for (auto event : {CCU_CLEAN_COLOR, CCU_CLEAN_DEPTH, CACHE_INVALIDATE7, CCU_RESOLVE_CLEAN}) {
                const auto h = words.at(i++);
                assert(cp_type7_opcode(h) == CP_EVENT_WRITE7 && type7_pkt_size(h) == 1);
                assert((words.at(i++) & 255) == unsigned(event));
            }
            for (auto op : {CP_WAIT_MEM_WRITES, CP_WAIT_FOR_IDLE, CP_WAIT_FOR_ME}) {
                const auto h = words.at(i++);
                assert(cp_type7_opcode(h) == op && !type7_pkt_size(h));
            }
            assert(i == words.size());
        }
        scene.end();
    }
}

static void viewportUpdates() {
    Scene s;
    s.start();
    using View = NmViewportScissorPayload;
    auto set = [&](const auto &payload) {
        const auto first = s.ib.word_count();
        assert(s.run(NM_CMD_SET_VIEWPORT_SCISSOR, &payload, sizeof payload) == NM_EMIT_OK);
        return Stream(s.ib, first);
    };
    View v{.width = 128, .height = 128, .zfar = 1, .scissor_w = 128, .scissor_h = 128,
           .viewport_count = 1, .guardband_horz = 446, .guardband_vert = 446};
    // The Metal encoder immediately sends the pass defaults again.
    assert(!set(v).packets);
    s.bind();
    s.triangle();
    v.origin_x = 2.5f;
    v.width = 100;
    v.guardband_horz = 400;
    const auto first = s.ib.word_count();
    const auto full = set(v);
    const auto fullWords = s.ib.word_count() - first;
    const auto guard = GRAS_CL_GUARDBAND_CLIP_ADJ(A8XX, .horz = 400u, .vert = 446u);
    assert(full.regs.at(guard.reg) == guard.value);
    assert(full.regs.at(REG_A8XX_GRAS_CL_VIEWPORT(0)) == fui(52.5f));
    assert(full.regs.at(REG_A8XX_GRAS_SC_VIEWPORT_SCISSOR(0) + 1) == (127u << 16 | 102u));
    s.triangle();
    s.p.color_write_mask = 3;
    s.bind();
    assert(s.run(NM_CMD_SET_DEPTH_BIAS, nullptr, 0, {0, 0, NM_DEPTH_BIAS_FLAG_APPLY_CLIP_MODE}) == NM_EMIT_OK);
    v.scissor_x = 7;
    v.scissor_y = 11;
    v.scissor_w = 23;
    v.scissor_h = 31;
    const auto before = s.ib.word_count();
    const auto delta = set(v);
    const auto deltaWords = s.ib.word_count() - before;
    assert(deltaWords == 3 && deltaWords < fullWords && delta.packets == 1 && delta.packets < full.packets);
    assert(delta.regs.size() == 2 && delta.regs.at(REG_A8XX_GRAS_SC_SCREEN_SCISSOR(0)) == (11u << 16 | 7u));
    assert(delta.regs.at(REG_A8XX_GRAS_SC_SCREEN_SCISSOR(0) + 1) == (41u << 16 | 29u));
    s.triangle();
    assert(!set(v).packets);
    const Stream draws(s.ib);
    assert(draws.draws.size() == 3 && draws.regs.at(guard.reg) == guard.value);
    assert(draws.regs.at(REG_A8XX_GRAS_CL_VIEWPORT(0)) == fui(52.5f));
    assert(draws.regs.at(REG_A8XX_GRAS_SC_VIEWPORT_SCISSOR(0) + 1) == (127u << 16 | 102u));
    printf("A830 viewport + guardband: %u dwords/%u packets; scissor only: %u dwords/%u packet\n",
           fullWords, full.packets, deltaWords, delta.packets);

    auto reject = [&](auto field, auto value) {
        auto bad = v;
        bad.*field = value;
        const auto pos = s.ib.word_count();
        assert(s.run(NM_CMD_SET_VIEWPORT_SCISSOR, &bad, sizeof bad) == NM_EMIT_ERR_INVALID_ARGUMENT);
        assert(s.ib.word_count() == pos);
    };
    for (auto field : {&View::scissor_w, &View::scissor_h}) reject(field, 0u);
    reject(&View::scissor_x, UINT32_MAX);
    reject(&View::scissor_y, 16354u);
    reject(&View::guardband_vert, 512u);
    reject(&View::viewport_index, 16u);
    reject(&View::viewport_count, 2u);
    reject(&View::flags, 1u);
    reject(&View::height, 0.f);
    reject(&View::width, 32769.f);
    reject(&View::origin_y, std::numeric_limits<float>::infinity());
    reject(&View::znear, std::numeric_limits<float>::quiet_NaN());
    reject(&View::zfar, 1.25f);

    v.znear = 0.75f;
    v.zfar = 0.25f;
    const auto depth = set(v);
    assert(depth.regs.at(REG_A8XX_GRAS_CL_VIEWPORT(0) + 4) == fui(0.75f));
    assert(depth.regs.at(REG_A8XX_GRAS_CL_VIEWPORT(0) + 5) == fui(-0.5f));
    assert(depth.regs.at(REG_A8XX_GRAS_CL_VIEWPORT_ZCLAMP(0)) == fui(0.25f));
    assert(depth.regs.at(RB_VIEWPORT_ZCLAMP_MAX_REG(A8XX, 0).reg) == fui(0.75f));

    // Slots are indexed by the payload, not by array position. The guardband
    // is a single register reduced over this command, not over cached slots.
    View pair[] = {v, v};
    pair[0].viewport_count = pair[1].viewport_count = 2;
    pair[0].viewport_index = 15;
    pair[0].guardband_horz = 511;
    pair[0].guardband_vert = 300;
    const auto both = set(pair);
    assert(both.regs.at(REG_A8XX_GRAS_CL_VIEWPORT(15) + 5) == fui(-0.5f));
    assert(both.regs.at(guard.reg) == GRAS_CL_GUARDBAND_CLIP_ADJ(A8XX, .horz = 400u, .vert = 300u).value);
    pair[0].scissor_w = 16384 - pair[0].scissor_x;
    const auto edge = set(pair);
    assert(edge.packets == 1 && edge.regs.at(REG_A8XX_GRAS_SC_SCREEN_SCISSOR(15) + 1) == (41u << 16 | 16383u));
    const auto single = set(v);
    assert(single.regs.size() == 1 && single.regs.at(guard.reg) == guard.value);
    s.end();
    s.start();
    const auto again = set(pair);
    assert(again.regs.at(REG_A8XX_GRAS_CL_VIEWPORT(0) + 5) == fui(-0.5f));
    assert(again.regs.at(REG_A8XX_GRAS_CL_VIEWPORT(15) + 5) == fui(-0.5f));
    s.end();
}

struct Extended {
    NmRenderPipelinePayload p;
    NmRenderPipelineMrtExtPayload m;
    NmRenderPipelineLinkageExtPayload l;
    NmRenderPipelineExt2Payload x;
};

static void driverParams() {
    Scene s;
    s.start();
    Extended full{};
    full.p = s.p;
    full.p.vs_constlen_vec4s = full.p.fs_constlen_vec4s = 20;
    full.m.mrt_count = 1;
    full.m.fs_depth_regid = full.m.fs_smask_regid = 0xfc;
    full.m.mrts[0] = {.pixel_format = NM_FMT_BGRA8_UNORM, .color_write_mask = 15};
    full.x.vs_driver_param_dwords = 3;
    auto bind = [&](uint32_t slot) {
        full.x.vs_driver_param_offset_vec4 = slot;
        assert(s.run(NM_CMD_BIND_RENDER_PIPELINE, &full, sizeof full) == NM_EMIT_OK);
    };
    auto direct = [&](uint32_t first, uint32_t base) {
        const auto pos = s.ib.word_count();
        assert(s.run(NM_CMD_DRAW_PRIMITIVES, nullptr, 0, {3, (3ull << 32) | first, (uint64_t(base) << 32) | 2}) == NM_EMIT_OK);
        Stream out(s.ib, pos);
        assert(out.draws.size() == 1 && out.draws[0][1] == 2 && out.draws[0][2] == 3);
        return out;
    };
    auto upload = [](const Stream &out, uint32_t slot, uint32_t first, uint32_t base) {
        const auto ctrl = CP_LOAD_STATE6_0_DST_OFF(slot) | CP_LOAD_STATE6_0_STATE_TYPE(ST6_CONSTANTS) |
            CP_LOAD_STATE6_0_STATE_SRC(SS6_DIRECT) | CP_LOAD_STATE6_0_STATE_BLOCK(SB6_VS_SHADER) | CP_LOAD_STATE6_0_NUM_UNIT(1);
        const std::vector<uint32_t> expected{ctrl, 0, 0, 0, first, base, 0};
        assert(out.events == std::vector<unsigned>({CP_LOAD_STATE6_GEOM, CP_DRAW_INDX_OFFSET}));
        assert(out.geomLoads.size() == 1 && out.geomLoads.front() == expected);
    };
    bind(16);
    const auto initial = direct(0, 0);
    upload(initial, 16, 0, 0);
    assert(initial.regs.at(REG_A6XX_VFD_INDEX_OFFSET) == 0 && initial.regs.at(REG_A6XX_VFD_INSTANCE_START_OFFSET) == 0);
    const auto before = s.ib.word_count();
    const auto repeat = direct(0, 0);
    assert(repeat.draws == initial.draws && repeat.packets == 1 && repeat.geomLoads.empty());
    assert(s.ib.word_count() - before == 4);
    upload(direct(5, 0), 16, 5, 0);
    upload(direct(5, 7), 16, 5, 7);
    const auto indexed = s.ib.word_count();
    const auto va = s.res[3].gpu_addr.va;
    assert(s.run(NM_CMD_DRAW_INDEXED_PRIMITIVES, nullptr, 0, {va, 3, (4ull << 32) | 3, (7ull << 32) | 5, 6}, 3) == NM_EMIT_OK);
    const Stream index(s.ib, indexed);
    assert(index.geomLoads.empty() && index.draws.size() == 1 && index.draws[0].size() == 7 && index.draws[0][1] == 4);

    // A partial second chunk touches slot 16. The preceding 16 vec4s,
    // the following slot and the fragment block must not evict it.
    uint8_t bytes[257]{};
    assert(s.run(NM_CMD_SET_GRAPHICS_CONSTANTS, bytes, 256, {0, 0}) == NM_EMIT_OK);
    assert(s.run(NM_CMD_SET_GRAPHICS_CONSTANTS, bytes, 16, {0, 17}) == NM_EMIT_OK);
    assert(s.run(NM_CMD_SET_GRAPHICS_CONSTANTS, bytes, 16, {4, 16}) == NM_EMIT_OK);
    assert(direct(5, 7).geomLoads.empty());
    assert(s.run(NM_CMD_SET_GRAPHICS_CONSTANTS, bytes, sizeof bytes, {0, 0}) == NM_EMIT_OK);
    upload(direct(5, 7), 16, 5, 7);
    for (uint32_t slot : {16u, 2u, 16u}) {
        bind(slot);
        upload(direct(5, 7), slot, 5, 7);
    }
    for (bool withIndex : {false, true}) {
        const auto pos = s.ib.word_count();
        if (withIndex)
            assert(s.run(NM_CMD_DRAW_INDEXED_PRIMITIVES_INDIRECT, nullptr, 0,
                         {va, s.res[4].gpu_addr.va, 3, (2ull << 32) | 3, 20}) == NM_EMIT_OK);
        else
            assert(s.run(NM_CMD_DRAW_PRIMITIVES_INDIRECT, nullptr, 0, {va, (2ull << 32) | 3, 16}, 3) == NM_EMIT_OK);
        const Stream indirect(s.ib, pos);
        assert(indirect.draws.size() == 1 && indirect.draws[0][2] == 2);
        assert((indirect.draws[0][1] & A6XX_CP_DRAW_INDIRECT_MULTI_1_DST_OFF__MASK) == A6XX_CP_DRAW_INDIRECT_MULTI_1_DST_OFF(16));
        const auto restored = direct(5, 7);
        upload(restored, 16, 5, 7);
        assert(restored.regs.at(REG_A6XX_VFD_INDEX_OFFSET) == 5 && restored.regs.at(REG_A6XX_VFD_INSTANCE_START_OFFSET) == 7);
    }
    s.end();
}

static void vertexRebind() {
    Scene s;
    s.start();
    s.bind();
    NmVertexInputPayload v{.binding_count = 1, .attr_count = 2};
    auto &buffer = v.bindings[0];
    buffer = {.va = s.res[3].gpu_addr.va, .size_bytes = 256, .stride = 16};
    v.attrs[0].vertex_format = NM_VTX_FMT_FLOAT2;
    v.attrs[1] = {.offset = 8, .vertex_format = NM_VTX_FMT_FLOAT2, .dst_regid = 4};
    auto set = [&] {
        const auto pos = s.ib.word_count();
        assert(s.run(NM_CMD_SET_VERTEX_BUFFERS, &v, sizeof v) == NM_EMIT_OK);
        return Stream(s.ib, pos);
    };
    const auto first = set();
    const auto fetch = REG_A6XX_VFD_FETCH_INSTR_INSTR(0);
    const auto dest = REG_A6XX_VFD_DEST_CNTL_INSTR(0);
    const auto addr = REG_A6XX_VFD_VERTEX_BUFFER_BASE(0);
    assert(first.regs.at(fetch + 2) == (first.regs.at(fetch) | A6XX_VFD_FETCH_INSTR_INSTR_OFFSET(8)));
    assert(first.regs.at(fetch + 3) == 1 && first.regs.at(dest + 1) == A6XX_VFD_DEST_CNTL_INSTR(1, .writemask = 3, .regid = 4).value);
    s.triangle();
    buffer.va += 256;
    const auto moved = set();
    assert(moved.packets == 1 && moved.regs.at(addr) == uint32_t(buffer.va) && moved.regs.at(addr + 1) == uint32_t(buffer.va >> 32));
    assert(moved.regs.at(addr + 2) == 256 && moved.regs.at(addr + 3) == 16);
    buffer.step_function = 1;
    const auto instanced = set();
    assert(instanced.regs.at(fetch) == (first.regs.at(fetch) | A6XX_VFD_FETCH_INSTR_INSTR_INSTANCED));
    assert(instanced.regs.at(fetch + 2) == (first.regs.at(fetch + 2) | A6XX_VFD_FETCH_INSTR_INSTR_INSTANCED));
    assert(instanced.regs.at(fetch + 3) == 1 && !instanced.regs.count(dest));
    s.p.vfd_instance_regid = 8;
    const auto pos = s.ib.word_count();
    s.bind();
    const Stream changed(s.ib, pos);
    assert(changed.regs.at(REG_A8XX_PC_VS_INPUT_CNTL) == PC_VS_INPUT_CNTL(A8XX, .instr_cnt = 2u, .sideband_cnt = 2u).value);
    assert(changed.regs.at(REG_A6XX_VFD_CNTL_1) ==
           A6XX_VFD_CNTL_1(.regid4vtx = 0, .regid4inst = 8, .regid4primid = 0xfc, .regid4viewid = 0xfc).value);
    assert(!set().packets);
    s.triangle();
    v.attr_count = 0;
    assert(set().regs.at(REG_A6XX_VFD_CNTL_0) == 0);
    v.attr_count = 2;
    v.attrs[1].dst_regid = 12;
    const auto restored = set();
    assert(restored.regs.at(REG_A6XX_VFD_CNTL_0) == first.regs.at(REG_A6XX_VFD_CNTL_0));
    assert(restored.regs.at(dest + 1) == A6XX_VFD_DEST_CNTL_INSTR(1, .writemask = 3, .regid = 12).value);
    assert(restored.regs.at(fetch + 2) == instanced.regs.at(fetch + 2));
    s.triangle();
    s.res[3].gpu_addr.size_bytes = 511;
    assert(s.run(NM_CMD_SET_VERTEX_BUFFERS, &v, sizeof v) == NM_EMIT_ERR_BOUNDS_OVERFLOW);
    s.res[3].gpu_addr.size_bytes = 512;
    s.end();
    s.start();
    s.bind();
    assert(set().regs.at(addr) == uint32_t(buffer.va));
    s.end();
}

static void recycledTables() {
    constexpr size_t small = NM_A830_BINDLESS_TABLE_BYTES;
    constexpr size_t large = NM_A830_BINDLESS_ARGBUF_TABLE_BYTES;
    std::vector<uint8_t> bo(large + small, 0xa5);
    DescriptorPages pages;
    pages.prepare(bo.size());
    pages.clear(bo.data(), 0, large);
    assert(std::all_of(bo.begin(), bo.begin() + large, [](auto v) { return !v; }));
    for (unsigned slot : {0u, 63u, 64u, 199u, 255u, 256u, 1279u}) {
        auto dst = pages.writeSlot(bo.data(), 0, slot);
        assert(reinterpret_cast<uint8_t *>(dst) == bo.data() + slot * NM_A830_BINDLESS_DESC_BYTES);
        std::memset(dst, 0xed, NM_A830_BINDLESS_DESC_BYTES);
    }
    pages.prepare(bo.size());
    pages.clear(bo.data(), small, small);
    assert(bo[small - 1] == 0xed && !bo[small] && bo[large - 1] == 0xed && bo[large] == 0xa5);
    *pages.writeSlot(bo.data(), small, 192) = UINT32_MAX;
    pages.clear(bo.data(), large, small);
    *pages.writeSlot(bo.data(), large, 1) = 1;
    pages.prepare(bo.size());
    pages.clear(bo.data(), 0, large);
    assert(std::all_of(bo.begin(), bo.begin() + large, [](auto v) { return !v; }));
    assert(bo[large + NM_A830_BINDLESS_DESC_BYTES] == 1);
}

int main() {
    recycledTables();
    feedbackBarriers();
    viewportUpdates();
    driverParams();
    vertexRebind();
    Scene t;
    t.start();
    t.bind();
    t.triangle();
    t.end();
    Stream stream(t.ib);
    assert(stream.events == std::vector<unsigned>({CP_BLIT, CP_DRAW_INDX_OFFSET}));
    assert(stream.draws.size() == 1 && stream.draws[0].size() == 3 && stream.draws[0][1] == 1 && stream.draws[0][2] == 3);
    assert((stream.draws[0][0] & 63) == DI_PT_TRILIST);
    assert(stream.regs.at(REG_A6XX_RB_A2D_CLEAR_COLOR_DW0) == 255 && stream.regs.at(REG_A6XX_RB_A2D_CLEAR_COLOR_DW0 + 1) == 128);
    assert(stream.regs.at(REG_A6XX_SP_VS_BASE + 1) == 1 && stream.regs.at(REG_A6XX_SP_VS_OUTPUT_REG(0)) == 0xf04);
    assert(stream.regs.at(REG_A8XX_GRAS_CL_VIEWPORT(0) + 3) == fui(-64.f));
    assert(stream.regs.at(REG_A6XX_RB_PS_OUTPUT_MASK) == 15);
    printf("Gen8 BGRA8 triangle: %u dwords, %zu distinct registers\n", t.ib.word_count(), stream.regs.size());

    // Only inspect commands emitted after each transition: an older register
    // value in the full stream must not hide missing state restoration.
    Scene offsets;
    offsets.start();
    offsets.bind();
    auto indexed = [&](uint32_t vertex, uint32_t instance, const uint32_t *restart = nullptr) {
        offsets.ib.clear();
        assert(offsets.run(41, restart, restart ? 8 : 0, {offsets.res[3].gpu_addr.va, 3,
            (1ull << 32) | 3, uint64_t(instance) << 32 | vertex, 6}, 3) == NM_EMIT_OK);
        return Stream(offsets.ib);
    };
    auto initialDraw = indexed(7, 9);
    assert(initialDraw.regs.at(REG_A8XX_PC_RESTART_INDEX) == 0xffff);
    assert(initialDraw.regs.at(REG_A6XX_VFD_INDEX_OFFSET) == 7);
    assert(initialDraw.regs.at(REG_A6XX_VFD_INSTANCE_START_OFFSET) == 9);
    auto repeated = indexed(7, 9);
    assert(repeated.draws == initialDraw.draws && !repeated.regs.count(REG_A8XX_PC_CNTL));
    assert(!repeated.regs.count(REG_A6XX_VFD_INDEX_OFFSET));
    const uint32_t custom[] = {2, 0xabcd1234};
    auto changed = indexed(7, 11, custom);
    assert(changed.regs.at(REG_A8XX_PC_RESTART_INDEX) == 0x1234);
    assert(changed.regs.at(REG_A6XX_VFD_INSTANCE_START_OFFSET) == 11);
    assert(offsets.run(52, nullptr, 0, {offsets.res[3].gpu_addr.va, (2ull << 32) | 3, 16}, 3) == NM_EMIT_OK);
    auto restored = indexed(7, 11);
    assert(restored.regs.at(REG_A8XX_PC_RESTART_INDEX) == 0xffff);
    assert(restored.regs.at(REG_A8XX_PC_CNTL) == initialDraw.regs.at(REG_A8XX_PC_CNTL));
    assert(restored.regs.at(REG_A6XX_VFD_INDEX_OFFSET) == 7);
    assert(restored.regs.at(REG_A6XX_VFD_INSTANCE_START_OFFSET) == 11);
    offsets.end();
    offsets.start();
    offsets.bind();
    assert(indexed(7, 11).regs == restored.regs);
    offsets.end();

    // A second PSO may change the live mask. Inactive slots must still be
    // disabled, and a subsequent pass must initialize them again.
    Scene rebind;
    rebind.start();
    auto first = rebind.ib.word_count();
    rebind.bind();
    const auto initial = rebind.ib.word_count() - first;
    rebind.triangle();
    rebind.p.color_write_mask = 3;
    first = rebind.ib.word_count();
    rebind.bind();
    assert(rebind.ib.word_count() - first < initial);
    const Stream updated(rebind.ib);
    assert(updated.regs.at(REG_A8XX_SP_MRT_BLEND_CNTL(0)) ==
           SP_MRT_BLEND_CNTL_REG(A8XX, 0, .component_write_mask = 3u).value);
    assert(updated.regs.at(REG_A8XX_SP_MRT_BLEND_CNTL(7)) == 0);
    rebind.end();
    rebind.start();
    first = rebind.ib.word_count();
    rebind.bind();
    assert(rebind.ib.word_count() - first == initial);
    rebind.end();

    Scene feedback;
    const auto sc = GRAS_SC_CNTL(A8XX, .single_prim_mode = FLUSH_PER_OVERLAP_AND_OVERWRITE);
    assert(feedback.run(1, &feedback.pass, sizeof feedback.pass, {1, 0, 1}) == NM_EMIT_OK);
    assert(Stream(feedback.ib).regs.at(sc.reg) == sc.value);
    feedback.end();
    feedback.start();
    assert(Stream(feedback.ib).regs.at(sc.reg) == GRAS_SC_CNTL(A8XX, .single_prim_mode = NO_FLUSH).value);
    feedback.end();
    feedback.pass.render_mode = NM_RENDER_MODE_GMEM;
    assert(feedback.run(1, &feedback.pass, sizeof feedback.pass, {1, 0, 1}) == NM_EMIT_ERR_UNSUPPORTED_FEATURE);

    Scene panel;
    auto &color = panel.pass.colors[0];
    auto &target = panel.res[0];
    color.va = target.gpu_addr.va = 0x800000000ull;
    panel.pass.render_width = color.width = target.width = 3392;
    panel.pass.render_height = color.height = target.height = 2400;
    color.stride_bytes = target.stride_bytes = color.width * 4;
    color.size_bytes = target.gpu_addr.size_bytes = color.array_pitch_bytes = color.stride_bytes * color.height;
    assert(!nm_a830_single_tile(color.width, color.height, color.pixel_format, color.layout));
    assert(!nm_a830_single_tile(128, 128, NM_FMT_BGRA8_UNORM, NM_LAYOUT_UBWC_4));
    assert(nm_a830_single_tile(128, 128, NM_FMT_RGBA8_UNORM, NM_LAYOUT_LINEAR));
    panel.start(); panel.bind(); panel.triangle(); panel.end();
    assert(Stream(panel.ib).events == std::vector<unsigned>({CP_BLIT, CP_DRAW_INDX_OFFSET}));
    // Loading an existing panel must not clear it or drain a nonexistent blit.
    const unsigned clearedDrains = Stream(panel.ib).drains;
    Scene loaded;
    loaded.pass.colors[0].load_action = NM_LOAD_ACTION_LOAD;
    loaded.start(); loaded.bind(); loaded.triangle(); loaded.end();
    const Stream load(loaded.ib);
    assert(load.events == std::vector<unsigned>({CP_DRAW_INDX_OFFSET}));
    assert(load.drains > 0 && load.drains < clearedDrains);
    // WindowServer recycles a heap VA from a 304x166 view for a 42x42 surface.
    Scene alias;
    auto &small = alias.res[5];
    auto &large = alias.res[0];
    auto &attachment = alias.pass.colors[0];
    attachment.va = large.gpu_addr.va = 0x800000000ull;
    small = large;
    large.width = 304; large.height = 166; large.stride_bytes = 1280;
    large.gpu_addr.size_bytes = 1280 * 166;
    alias.pass.render_width = attachment.width = small.width = 42;
    alias.pass.render_height = attachment.height = small.height = 42;
    attachment.stride_bytes = small.stride_bytes = 256;
    attachment.array_pitch_bytes = 256 * 42;
    attachment.size_bytes = small.gpu_addr.size_bytes = 12288;
    alias.start(); alias.bind(); alias.triangle(); alias.end();
    small.visibility.gpu_access_mask = 1;
    assert(alias.run(1, &alias.pass, sizeof alias.pass) == NM_EMIT_ERR_BOUNDS_OVERFLOW);
    small.visibility.gpu_access_mask = 3;
    small.gpu_addr.size_bytes = 4096;
    assert(alias.run(1, &alias.pass, sizeof alias.pass) == NM_EMIT_ERR_BOUNDS_OVERFLOW);
    Scene tiles;
    tiles.pass.render_mode = NM_RENDER_MODE_GMEM;
    tiles.res[4] = tiles.res[0];
    tiles.res[0].width = 256;
    tiles.res[4].visibility.capability_flags = 0;
    assert(tiles.run(1, &tiles.pass, sizeof tiles.pass) == NM_EMIT_ERR_UNSUPPORTED_FEATURE);
    tiles.res[4].visibility.capability_flags = NM_VIS_GMEM_APPROVED_BY_BACKEND;
    tiles.start(); tiles.end();
    Scene budget;
    budget.start();
    budget.p.vs_constlen_vec4s = 255;
    budget.p.fs_constlen_vec4s = 256;
    budget.bind();
    budget.p.fs_constlen_vec4s = 257;
    assert(budget.run(42, &budget.p, sizeof budget.p) == NM_EMIT_ERR_BOUNDS_OVERFLOW);
    Scene readOnly;
    readOnly.res[0].visibility.gpu_access_mask = 1;
    assert(readOnly.run(1, &readOnly.pass, sizeof readOnly.pass) == NM_EMIT_ERR_BOUNDS_OVERFLOW);

    Scene g;
    g.pass.render_mode = NM_RENDER_MODE_GMEM;
    g.start(); g.bind(); g.triangle(); g.end();
    const Stream tile(g.ib);
    assert(tile.events == std::vector<unsigned>({CCU_RESOLVE, CP_DRAW_INDX_OFFSET, CCU_RESOLVE}));
    // A 128-wide target occupies two 96-pixel blocks. Resolve uses 32x16 units.
    assert(tile.regs.at(0x88d3) == (8u << 16 | 6u));
    assert(Stream(panel.ib).regs.at(0x88d3) == 0);
    g.pass.render_width = 127;
    assert(g.run(1, &g.pass, sizeof g.pass) == NM_EMIT_ERR_UNSUPPORTED_FEATURE);

    Scene b;
    b.res[5].token.kind = NM_RES_TEXTURE_2D;
    b.res[5].width = b.res[5].height = 64;
    b.res[5].layout = NM_LAYOUT_TILED_6_3;
    b.res[5].pixel_format = NM_FMT_DEPTH32_FLOAT_STENCIL8;
    b.res[5].stride_bytes = 256;
    b.pass.render_width = b.pass.render_height = 64;
    b.pass.has_depth_stencil = 1;
    b.pass.stencil_clear_value = 42;
    b.pass.depth_stencil = {.va = b.res[5].gpu_addr.va, .size_bytes = 65536, .width = 64, .height = 64,
        .stride_bytes = 256, .array_pitch_bytes = 24576, .pixel_format = NM_FMT_DEPTH32_FLOAT_STENCIL8,
        .layout = NM_LAYOUT_TILED_6_3, .load_action = 2, .store_action = 1, .clear_value = {fui(1.f)}, .sample_count = 1};
    // No color clear: either independent depth/stencil clear still needs
    // visibility before the first draw, even with separate stencil actions.
    for (uint32_t stencilLoad : {NM_LOAD_ACTION_LOAD, NM_LOAD_ACTION_CLEAR}) {
        Scene z;
        z.res[5] = b.res[5];
        z.pass = b.pass;
        z.pass.colors[0].load_action = NM_LOAD_ACTION_LOAD;
        z.pass.depth_stencil.load_action = stencilLoad == NM_LOAD_ACTION_LOAD ? NM_LOAD_ACTION_CLEAR : NM_LOAD_ACTION_LOAD;
        z.pass.depth_stencil.flags = NM_ATT_FLAG_HAS_STENCIL_ACTIONS | stencilLoad;
        z.start();
        const Stream setup(z.ib);
        assert(setup.events == std::vector<unsigned>({CP_BLIT}) && !setup.clearPending);
    }
    b.start();
    b.p.vfd_vertex_regid = 0xfc;
    b.p.blend_enable = 1;
    b.p.src_rgb_factor = NM_BLEND_SRC_ALPHA;
    b.p.dst_rgb_factor = NM_BLEND_ONE_MINUS_SRC_ALPHA;
    b.p.src_alpha_factor = NM_BLEND_ONE;
    b.p.vs_out_count = 2;
    b.p.num_nonpos_var = b.p.pos_loc = 4;
    b.p.vpc_stride = 8;
    Extended full{};
    full.p = b.p;
    full.m.mrt_count = 1;
    full.m.fs_depth_regid = full.m.fs_smask_regid = 0xfc;
    full.m.mrts[0] = {.pixel_format = NM_FMT_BGRA8_UNORM, .color_write_mask = 15, .blend_enable = 1, .src_rgb_factor = 4, .dst_rgb_factor = 5};
    auto &l = full.l;
    l.flags = NM_LINK_FLAG_HAS_VARMASK | NM_LINK_FLAG_NEED_PIXLOD;
    l.sp_out_reg_count = l.sp_vpc_dst_count = 1;
    l.layer_loc = l.viewport_loc = l.viewid_loc = l.primid_loc = 255;
    l.fs_face_regid = l.fs_sample_id_regid = l.fs_sample_mask_in_regid = l.fs_coord_xy_regid = l.fs_coord_zw_regid = l.fs_stencilref_regid = 0xfc;
    std::fill_n(l.fs_ij_regid + 1, 6, 0xfc);
    l.vs_out_reg[0] = 0x0f040f00;
    l.vs_vpc_dst[0] = 0x400;
    l.varmask[0] = 15;
    auto bindLink = [&] {
        const auto pos = b.ib.word_count();
        assert(b.run(NM_CMD_BIND_RENDER_PIPELINE, &full, sizeof full) == NM_EMIT_OK);
        return Stream(b.ib, pos);
    };
    const auto disable = VPC_VARYING_LM_TRANSFER_CNTL_DISABLE(A8XX, 0).reg;
    const auto interp = VPC_VARYING_INTERP_MODE_MODE(A8XX, 0).reg;
    const auto replace = VPC_VARYING_REPLACE_MODE_MODE(A8XX, 0).reg;
    const auto linked = bindLink();
    assert(linked.regs.at(disable) == ~15u && linked.regs.at(disable + 3) == UINT32_MAX);
    assert(linked.regs.at(interp) == 0 && linked.regs.at(replace) == 0);
    full.p.fs_va += 128;
    const auto sameLayout = bindLink();
    assert(sameLayout.regs.at(REG_A6XX_SP_PS_BASE) == uint32_t(full.p.fs_va));
    assert(!sameLayout.regs.count(disable) && !sameLayout.regs.count(interp) && !sameLayout.regs.count(replace));
    assert(!sameLayout.regs.count(REG_A6XX_VFD_CNTL_2) && linked.regs.count(REG_A6XX_VFD_CNTL_2));
    l.varmask[0] = 3;
    l.vpc_interp_mode[0] = 1;
    l.vpc_ps_repl_mode[0] = 2;
    l.primid_loc = 3;
    const auto relink = bindLink();
    assert(relink.regs.at(disable) == ~3u && relink.regs.at(interp) == 1 && relink.regs.at(replace) == 2);
    assert(relink.regs.at(REG_A6XX_VFD_CNTL_6) == A6XX_VFD_CNTL_6_PRIMID4PSEN);
    full.p.fs_va = b.p.fs_va;
    l.varmask[0] = 15;
    l.vpc_interp_mode[0] = l.vpc_ps_repl_mode[0] = 0;
    l.primid_loc = 255;
    const auto reset = bindLink();
    assert(reset.regs.at(disable) == ~15u && reset.regs.at(interp) == 0 && reset.regs.at(replace) == 0);
    assert(reset.regs.at(REG_A6XX_VFD_CNTL_6) == 0);
    NmDepthStencilPayload ds{.depth_test_enable = 1, .depth_write_enable = 1, .depth_compare_func = 1, .stencil_enable = 1};
    assert(b.run(45, &ds, sizeof ds) == NM_EMIT_OK);
    NmViewportScissorPayload vp{.origin_x = 2, .width = 48, .height = 56, .zfar = 1,
        .scissor_x = 7, .scissor_y = 13, .scissor_w = 24, .scissor_h = 24, .viewport_count = 1,
        .guardband_horz = 446, .guardband_vert = 446};
    assert(b.run(43, &vp, sizeof vp) == NM_EMIT_OK);
    assert(b.run(46, nullptr, 0, {fui(0.25f), 0}) == NM_EMIT_OK);
    assert(b.run(54, nullptr, 0, {fui(0.125f), 0, NM_DEPTH_BIAS_FLAG_POLY_OFFSET_EN}) == NM_EMIT_OK);
    NmFsPrefetchPayload pf{.count = 1};
    pf.cmds[0] = {.samp_bindless_id = 160, .tex_bindless_id = 32, .wrmask = 15, .bindless = 1, .cmd = TEX_PREFETCH_SAM};
    assert(b.run(51, &pf, sizeof pf) == NM_EMIT_OK);
    NmVertexInputPayload input{.binding_count = 1, .attr_count = 1};
    input.bindings[0] = {.va = b.res[3].gpu_addr.va, .size_bytes = 256, .stride = 16};
    input.attrs[0].vertex_format = NM_VTX_FMT_FLOAT2;
    input.attrs[0].dst_regid = (15u << 8) | 8u;
    assert(b.run(44, &input, sizeof input) == NM_EMIT_OK);
    assert(Stream(b.ib).regs.at(REG_A6XX_VFD_DEST_CNTL_INSTR(0)) ==
           A6XX_VFD_DEST_CNTL_INSTR(0, .writemask = 15, .regid = 8).value);
    input.attrs[0].vertex_format = NM_VTX_FMT_FLOAT4;
    input.attrs[0].dst_regid = (3u << 8) | 4u;
    assert(b.run(44, &input, sizeof input) == NM_EMIT_OK);
    assert(Stream(b.ib).regs.at(REG_A6XX_VFD_DEST_CNTL_INSTR(0)) ==
           A6XX_VFD_DEST_CNTL_INSTR(0, .writemask = 3, .regid = 4).value);
    input.attrs[0].dst_regid = 16u << 8;
    assert(b.run(44, &input, sizeof input) == NM_EMIT_ERR_BOUNDS_OVERFLOW);
    assert(b.run(48, nullptr, 0, {0, b.res[4].gpu_addr.va}, 4) == NM_EMIT_OK);
    assert(b.run(49, nullptr, 0, {4, 0, b.res[4].gpu_addr.va, 32}, 4) == NM_EMIT_OK);
    const uint32_t imm = 42;
    assert(b.run(47, &imm, 4, {0, 2}) == NM_EMIT_OK);
    assert(b.run(41, nullptr, 0, {b.res[3].gpu_addr.va + 256, 3, (2ull << 32) | 3, 1, 6}, 3) == NM_EMIT_OK);
    assert(b.run(52, nullptr, 0, {b.res[3].gpu_addr.va, (2ull << 32) | 3, 16}, 3) == NM_EMIT_OK);
    assert(b.run(53, nullptr, 0, {b.res[3].gpu_addr.va, b.res[4].gpu_addr.va, 3, (1ull << 32) | 3, 20}) == NM_EMIT_OK);
    assert(b.run(53, nullptr, 0, {b.res[3].gpu_addr.va, b.res[4].gpu_addr.va + 65520, 3, (1ull << 32) | 3, 20}) == NM_EMIT_ERR_BOUNDS_OVERFLOW);
    assert(b.run(41, nullptr, 0, {b.res[3].gpu_addr.va + 65532, 3, (2ull << 32) | 3, 1, 6}, 3) == NM_EMIT_ERR_BOUNDS_OVERFLOW);
    b.end();
    Stream q(b.ib);
    assert(q.draws.size() == 3 && q.draws[0].size() == 7 && q.draws[0][6] == 3 && q.draws[1].size() == 6 && q.draws[2].size() == 9);
    assert(q.regs.at(REG_A6XX_RB_A2D_CLEAR_COLOR_DW0) == 42);
    assert(q.regs.at(REG_A6XX_RB_STENCIL_BUFFER_BASE) == uint32_t(b.res[5].gpu_addr.va + 16384));
    assert(q.regs.at(REG_A6XX_SP_VS_VPC_DEST_REG(0)) == 0x400);
    assert(q.regs.at(REG_A6XX_VFD_VERTEX_BUFFER_BASE(0) + 2) == 256);
    assert(q.regs.at(REG_A8XX_SP_MRT_BLEND_CNTL(0)) & 1);
    assert(q.regs.at(REG_A6XX_RB_BLEND_CONSTANT_RED_FP32) == fui(0.25f));
    assert(q.regs.at(REG_A6XX_SP_PS_INITIAL_TEX_INDEX_CMD(0)) == ((32u << 16) | 160u));
    assert(q.regs.at(REG_A8XX_GRAS_SC_SCREEN_SCISSOR(0)) == ((13u << 16) | 7u));
    Scene u;
    auto &rt = u.pass.colors[0];
    auto &res = u.res[0];
    NmA830Ubwc5Layout layout{};
    assert(nm_a830_compute_ubwc5_layout(128, 128, rt.pixel_format, 1, 1, 1, &layout) == NM_EMIT_OK);
    res.visibility.capability_flags = NM_VIS_UBWC_APPROVED_BY_BACKEND;
    res.layout = rt.layout = NM_LAYOUT_UBWC_4;
    res.gpu_addr.size_bytes = rt.size_bytes = layout.total_bo_bytes;
    u.start(); u.bind(); u.triangle(); u.end();
    Stream ubwc(u.ib);
    assert(ubwc.regs.at(REG_A6XX_RB_MRT_BASE(0)) == uint32_t(rt.va + layout.pixel_offset));
    assert(ubwc.regs.at(REG_A6XX_RB_COLOR_FLAG_BUFFER_ADDR(0)) == uint32_t(rt.va));
    printf("Single-tile GMEM + full reflection, tiled Z/S, indexed and both indirect paths passed\n");
}
