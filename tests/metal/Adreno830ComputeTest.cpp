// SPDX-License-Identifier: BSD-2-Clause-Patent
// Pass runtime_examples.air, an isolated cache directory and emit_a830_compute_grids output.
#include "Adreno830Compute.h"
#include "air_to_nir/air_cache_cabi.h"

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <span>

#define CHECK(expr) do { if (!(expr)) { std::fprintf(stderr, "%d: %s\n", __LINE__, #expr); std::abort(); } } while (0)

namespace {
using nm::pm4_a830::A830IbBuilder;
using Words = std::span<const uint32_t>;

// Parse both native register packets and CP_CONTEXT_REG_BUNCH; match complete
// packet boundaries, not a substring of a shader address or constant upload.
struct Stream {
    Words remaining;
    Words take(uint32_t op, bool reg = false) {
        CHECK(!remaining.empty());
        const uint32_t h = remaining.front();
        const uint32_t n = h & (reg ? 0x7f : 0x3fff);
        CHECK(h == (reg ? pm4_pkt4_hdr(op, n) : pm4_pkt7_hdr(op, n)));
        CHECK(remaining.size() > n);
        auto result = remaining.subspan(1, n);
        remaining = remaining.subspan(1 + n);
        return result;
    }
    void expect(uint32_t op, std::initializer_list<uint32_t> expected, bool reg = false) {
        auto packet = take(op, reg);
        CHECK(std::equal(packet.begin(), packet.end(), expected.begin(), expected.end()));
    }
    void reg(uint32_t index, std::initializer_list<uint32_t> expected) { expect(index, expected, true); }
};

uint32_t value(Words pairs, uint32_t reg) {
    CHECK(!(pairs.size() & 1));
    for (size_t i = 0; i < pairs.size(); i += 2) if (pairs[i] == reg) return pairs[i + 1];
    std::abort();
}

NmCommandRecord command(uint16_t opcode, uint32_t start, uint32_t count,
                        std::array<uint64_t, 5> args, uint32_t bytes = 0) {
    NmCommandRecord cmd{};
    cmd.opcode = opcode;
    cmd.resource_start = start;
    cmd.resource_count = count;
    cmd.payload_bytes = bytes;
    std::copy(args.begin(), args.end(), cmd.inline_args);
    return cmd;
}

uint64_t xy(uint32_t x, uint32_t y) { return x | (uint64_t(y) << 32); }

NmResourceDescriptor resource(uint16_t kind, uint64_t va, uint64_t size) {
    NmResourceDescriptor r{};
    r.token.kind = kind;
    r.gpu_addr.va = va;
    r.gpu_addr.size_bytes = size;
    return r;
}

void exercise(const NmAirCompiledShader &shader, const char *gridPath) {
    const auto &r = shader.reflection;
    CHECK(r.cs_wgid_constid == 0xc0 && r.cs_local_id_regid == 0);
    CHECK(r.cs_driver_ubo_dwords >= 9 && r.cs_driver_ubo_dwords <= 16 && r.cs_driver_ubo_idx < 16);
    CHECK(r.cs_num_workgroups_constid == 0xfc && r.cs_wgsize_constid == 0xfc);
    CHECK((r.flags & NM_AIR_REFL_PREAMBLE_CONSTS) && !(r.flags & NM_AIR_REFL_DOUBLE_THREADSIZE));
    CHECK(shader.ir3_byte_count == r.binary_bytes && r.instrlen_blocks && !r.pvtmem_size_bytes);
    const uint32_t flags = 0x1e | ((r.flags & NM_AIR_REFL_EARLY_PREAMBLE) ? 1 : 0) |
                           (r.flags & (NM_AIR_REFL_CS_FORCE_LINEAR | NM_AIR_REFL_CS_ROUND_ROBIN));
    std::array<uint32_t, 18> refl{r.instrlen_blocks, r.shared_size_bytes, 0, flags,
        r.cs_local_id_regid, 0xfc, r.cs_wgid_constid, 0xfc, 0xfc, 4, 4};
    const NmResourceDescriptor resources[] = {
        resource(NM_RES_SHADER_BINARY, 0x100100000, shader.ir3_byte_count),
        resource(NM_RES_DESCRIPTOR_POOL, 0x200000000, 0x10000),
        resource(NM_RES_BUFFER, 0x300000000, 4096),
        resource(NM_RES_BUFFER, 0x400000000, 4096),
        resource(NM_RES_BUFFER, 0x500000000, 6 * 4194304),
    };
    auto bind = command(10, 0, 1, {resources[0].gpu_addr.va, r.constlen_vec4s,
        r.full_reg_footprint, r.half_reg_footprint, r.branchstack}, sizeof refl);
    auto pool = command(13, 1, 1, {0, 0x200002000});
    auto ubo = command(49, 2, 1, {5, r.cs_driver_ubo_idx, 0x300000080, 64});
    auto direct = command(11, 0, 0, {xy(7, 3), 2, xy(8, 4), 2});
    auto indirect = command(12, 3, 1, {0x400000ff4, xy(16, 2), xy(1, 0xfc), 0, 0x300000080});
    auto push = command(47, 0, 0, {5, 2}, 5);
    A830IbBuilder ib;
    adreno830::ComputeState state;
    auto emit = [&](const NmCommandRecord &cmd, const void *bytes = nullptr) {
        return adreno830::compute(state, ib, cmd, static_cast<const uint8_t *>(bytes), resources, std::size(resources));
    };
    CHECK(emit(direct) == NM_EMIT_ERR_INVALID_ARGUMENT);
    uint8_t unaligned[sizeof refl + 1];
    std::memcpy(unaligned + 1, refl.data(), sizeof refl);
    CHECK(emit(bind, unaligned + 1) == NM_EMIT_OK);
    CHECK(emit(pool) == NM_EMIT_OK);
    CHECK(emit(ubo) == NM_EMIT_OK);
    CHECK(emit(direct) == NM_EMIT_OK);
    Stream s{ib.words()};
    auto regs = s.take(92);
    CHECK(value(regs, 0xab1f) == 0x20);
    CHECK(value(regs, 0xa9c2) == 0x00fcfcc0);
    CHECK(value(regs, 0xa9c6) == 0);
    CHECK(value(regs, 0xa9bb) == 0x10f);
    CHECK(value(regs, 0xa9bc) == r.instrlen_blocks);
    CHECK(value(regs, 0xa9b4) == 0x100000 && value(regs, 0xa9b5) == 1);
    CHECK(value(regs, 0xa9b0) == (0x80100000u | (r.branchstack << 13) | (r.full_reg_footprint << 7) |
          (r.half_reg_footprint << 1) | ((flags & 1) << 23) | ((flags & (1u << 21)) << 1)));
    CHECK(value(regs, 0xa9b1) == 1);
    s.reg(0xa9e8, {0x2003, 2});
    s.reg(0xa9c0, {1});
    s.expect(52, {0x748000u + r.cs_driver_ubo_idx, 0, 0, 0x80, 0x80003});
    s.reg(0xa9db, {0x14400afc});
    s.expect(101, {A8XX_CP_SET_MARKER_0_MODE(RM6_COMPUTE)});
    s.reg(0xa9d4, {0x40301f, 56, 0, 12, 0, 4, 0});
    s.reg(0xa9df, {0x40301c});
    s.expect(51, {0, 7, 3, 2});
    CHECK(s.remaining.empty());
    std::printf("AIR scale_and_offset: %zu bytes IR3, driver UBO %u (%u words), direct PM4 %u dwords\n",
                shader.ir3_byte_count, r.cs_driver_ubo_idx, r.cs_driver_ubo_dwords, ib.word_count());

    std::ifstream gridInput(gridPath, std::ios::binary);
    std::vector<uint8_t> batch(std::istreambuf_iterator<char>{gridInput}, {});
    CHECK(nm_command_batch_validate(batch.data(), batch.size(), 1) == NM_EMIT_OK);
    NmCommandBatchHeader hdr;
    std::memcpy(&hdr, batch.data(), sizeof hdr);
    const uint32_t expected[][7] = {
        // globals xyz, last group register, rounded group counts xyz
        {56, 12, 4, 0x40301c, 7, 3, 2},
        {51, 10, 3, 0x1008, 7, 3, 2},
        {1, 1, 1, 0, 1, 1, 1},
        {UINT32_MAX, 4, 2, 0x403018, 0x20000000, 1, 1},
    };
    CHECK(hdr.command_count == std::size(expected));
    for (uint32_t i = 0; i < hdr.command_count; ++i) {
        NmCommandRecord cmd;
        std::memcpy(&cmd, batch.data() + hdr.commands_offset + i * sizeof cmd, sizeof cmd);
        if (!i) CHECK(cmd.inline_args[3] == 2); // no extension on full groups
        ib.clear();
        CHECK(emit(cmd) == NM_EMIT_OK);
        Stream g{ib.words()};
        const auto &e = expected[i];
        g.reg(0xa9db, {0x14400afc});
        g.expect(101, {A8XX_CP_SET_MARKER_0_MODE(RM6_COMPUTE)});
        g.reg(0xa9d4, {0x40301f, e[0], 0, e[1], 0, e[2], 0});
        g.reg(0xa9df, {e[3]});
        g.expect(51, {0, e[4], e[5], e[6]});
        CHECK(g.remaining.empty());
    }

    ib.clear();
    CHECK(emit(indirect) == NM_EMIT_OK);
    Stream t{ib.words()};
    t.reg(0xa9db, {0x24400afc});
    t.expect(38, {});
    t.expect(19, {});
    for (uint32_t i = 0; i < 12; i += 4) t.expect(115, {0, 0x80 + i, 3, 0xff4 + i, 4});
    t.expect(18, {});
    CHECK((t.take(70).front() & 255) == 51);
    t.expect(38, {});
    t.reg(0xa9d5, {0, 0, 0, 0, 0, 0});
    t.reg(0xa9df, {0x103c});
    t.expect(101, {A8XX_CP_SET_MARKER_0_MODE(RM6_COMPUTE)});
    t.reg(0xa9d4, {0x103f});
    t.expect(38, {});
    t.expect(19, {});
    t.expect(65, {0, 0xff4, 4, 0x103c});
    CHECK(t.remaining.empty());

    ib.clear();
    bind.inline_args[1] = 300;
    refl[1] = 32768;
    refl[3] = 0x30009f;
    refl[12] = 0;
    refl[13] = 5;
    refl[14] = 512;
    refl[16] = refl[17] = 4194304;
    CHECK(emit(bind, refl.data()) == NM_EMIT_OK);
    CHECK(emit(indirect) == NM_EMIT_ERR_INVALID_ARGUMENT); // no UBO left after rebind
    const uint8_t data[]{0, 1, 2, 3, 4, 5};
    CHECK(emit(push, data + 1) == NM_EMIT_OK);
    indirect.inline_args[2] = xy(1, 3);
    CHECK(emit(indirect) == NM_EMIT_OK);
    Stream u{ib.words()};
    regs = u.take(92);
    CHECK(value(regs, 0xa9b1) == 0x7f);
    CHECK(value(regs, 0xa9b6) == 1 && value(regs, 0xa9b8) == 5);
    CHECK(value(regs, 0xa9b9) == 0x80000400 && value(regs, 0xa9bd) == 2048);
    CHECK((value(regs, 0xa9b0) & 0x400000) && !(value(regs, 0xa9c3) & 0x8000));
    u.expect(52, {0x744002, 0, 0, 0x04030201, 5, 0, 0});
    u.take(0xa9db, true);
    u.take(38); u.take(19);
    for (int i = 0; i < 3; ++i) u.take(115);
    u.expect(61, {0x8c, 3, 3});
    u.take(18); u.take(70); u.take(38);
    u.expect(52, {0x764003, 0x80, 3});

    ib.clear();
    refl[6] = 8;
    CHECK(emit(bind, refl.data()) == NM_EMIT_ERR_INVALID_ARGUMENT);
    refl[6] = 0xc0;
    refl[2] = 1;
    CHECK(emit(bind, refl.data()) == NM_EMIT_ERR_UNSUPPORTED_FEATURE);
    refl[2] = 0;
    refl[16] /= 2;
    CHECK(emit(bind, refl.data()) == NM_EMIT_ERR_INVALID_ARGUMENT);
    pool.inline_args[1] += 64;
    CHECK(emit(pool) == NM_EMIT_ERR_INVALID_ALIGNMENT);
    pool.inline_args[1] = 0x300000000;
    CHECK(emit(pool) == NM_EMIT_ERR_BOUNDS_OVERFLOW);
    push.inline_args[1] = 300;
    CHECK(emit(push, data) == NM_EMIT_ERR_BOUNDS_OVERFLOW);
    direct.inline_args[3] = xy(2, 0x80000008); // tail X=9 exceeds nominal X=8
    CHECK(emit(direct) == NM_EMIT_ERR_INVALID_ARGUMENT);
    direct.inline_args[3] = 2;
    direct.inline_args[0] = xy(UINT32_MAX, 2);
    CHECK(emit(direct) == NM_EMIT_ERR_BOUNDS_OVERFLOW);
    direct.inline_args[2] = xy(1024, 2);
    CHECK(emit(direct) == NM_EMIT_ERR_INVALID_ARGUMENT);
    indirect.inline_args[4] = 0;
    CHECK(emit(indirect) == NM_EMIT_ERR_INVALID_ALIGNMENT);
    indirect.inline_args[0] += 4;
    indirect.inline_args[2] = xy(1, 0xfc);
    CHECK(emit(indirect) == NM_EMIT_ERR_BOUNDS_OVERFLOW);
    CHECK(ib.words().empty());
    adreno830::ComputeState empty;
    A830IbBuilder tiny(1);
    CHECK(adreno830::compute(empty, tiny, bind, unaligned + 1, resources, std::size(resources)) == NM_EMIT_ERR_OUT_OF_CAPACITY);
    CHECK(!empty.bound);
}
} // namespace

int main(int argc, char **argv) {
    CHECK(argc == 4);
    std::ifstream input(argv[1], std::ios::binary);
    std::vector<uint8_t> bytes(std::istreambuf_iterator<char>{input}, {});
    CHECK(!bytes.empty());
    NmAirCompiler *compiler = nullptr;
    constexpr uint32_t chip = NM_AIR_CHIP_ADRENO_830_KGSL;
    CHECK(nm_air_compiler_create(chip, &compiler) == NM_AIR_OK && nm_air_compiler_has_mesa_backend(compiler));
    NmAirCompileRequest req{};
    req.bitcode_bytes = bytes.data();
    req.bitcode_size = bytes.size();
    req.flags = NM_AIR_FLAG_ALLOW_FP16 | NM_AIR_FLAG_BINDLESS;
    req.function_name = "scale_and_offset";
    NmAirCompiledShader shader{}, cached{};
    CHECK(nm_air_compile(compiler, &req, &shader) == NM_AIR_OK);
    NmAirCacheKey key{};
    CHECK(nm_air_cache_compute_key(chip, &req, &key) == NM_AIR_OK);
    CHECK(nm_air_cache_store(argv[2], &key, &shader) == NM_AIR_CACHE_STORED);
    CHECK(nm_air_cache_load(argv[2], chip, &key, &cached) == NM_AIR_CACHE_HIT);
    CHECK(cached.reflection.cs_driver_ubo_idx == shader.reflection.cs_driver_ubo_idx);
    CHECK(cached.reflection.cs_driver_ubo_dwords == shader.reflection.cs_driver_ubo_dwords);
    exercise(cached, argv[3]);
    nm_air_shader_free(&cached);
    nm_air_shader_free(&shader);
    nm_air_compiler_destroy(compiler);
    std::puts("PASS Gen8 AIR/cache, pipeline, grids, descriptors, constants, indirect driver UBO and error cases");
}
