// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "air_to_nir/air_to_nir_cabi.h"
#include "Sm8750GpuInputs.h"
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <vector>

int main(int argc, char **argv)
{
    if (argc != 4) {
        std::fprintf(stderr, "usage: %s INPUT.air|INPUT.metallib FUNCTION OUT.ir3\n", argv[0]);
        return 2;
    }
    std::ifstream file(argv[1], std::ios::binary);
    std::vector<uint8_t> bytes(std::istreambuf_iterator<char>{file}, {});
    if (bytes.size() < 4) return 2;
    NmAirCompiler *compiler = nullptr;
    if (nm_air_compiler_create(SM8750_GPU_CHIP_ID, &compiler) != NM_AIR_OK ||
        !nm_air_compiler_has_mesa_backend(compiler)) return 1;
    NmAirCompileRequest req{};
    if (!std::memcmp(bytes.data(), "MTLB", 4)) {
        req.metallib_bytes = bytes.data();
        req.metallib_size = bytes.size();
    } else {
        req.bitcode_bytes = bytes.data();
        req.bitcode_size = bytes.size();
        req.local_size_override[0] = 64;
        req.local_size_override[1] = req.local_size_override[2] = 1;
    }
    req.function_name = argv[2];
    req.flags = NM_AIR_FLAG_ALLOW_FP16 | NM_AIR_FLAG_BINDLESS | NM_AIR_FLAG_CAPTURE_NIR |
                NM_AIR_FLAG_CAPTURE_DISASM | NM_AIR_FLAG_VERIFY_MTLB_SHA;
    NmAirCompiledShader sh{};
    NmAirStatus st = nm_air_compile(compiler, &req, &sh);
    const NmAirReflection &r = sh.reflection;
    const size_t code = size_t(r.sizedwords) * 4;
    bool ok = st == NM_AIR_OK && sh.ir3_bytes && code && !(code % 8) &&
              code <= sh.ir3_byte_count && sh.ir3_byte_count == r.binary_bytes &&
              sh.nir_bytes && sh.disasm_bytes && r.chip_id == SM8750_GPU_CHIP_ID &&
              r.flags & NM_AIR_REFL_PREAMBLE_CONSTS && r.flags & NM_AIR_REFL_QCTDD10982019_PVTMEM2X &&
              !(r.flags & NM_AIR_REFL_DOUBLE_THREADSIZE) && !r.imm_word_count;
    if (ok && r.constant_data_size)
        ok = r.constant_data_offset >= code && r.constant_data_offset <= r.binary_bytes &&
             r.constant_data_size <= r.binary_bytes - r.constant_data_offset;
    if (ok && !std::strcmp(argv[2], "scale_and_offset")) {
        ok = r.stage == NM_AIR_STAGE_COMPUTE && r.binding_count == 3;
        if (req.metallib_bytes) {
            // No local-size override: the preamble reads local_group_size_xyz from the driver UBO.
            ok = ok && r.cs_driver_ubo_idx < 16 && r.cs_driver_ubo_dwords >= 11 &&
                 r.cs_driver_ubo_dwords <= 16 && r.cs_wgsize_constid == NM_AIR_INVALID_REGID;
        } else {
            ok = ok && r.local_size[0] == 64 && r.local_size[1] == 1 && r.local_size[2] == 1;
        }
        for (unsigned i = 0; ok && i < 3; ++i) {
            const auto &b = r.bindings[i];
            ok = b.metal_index == i && b.desc_slot == i && !b.desc_set &&
                 b.kind == (i == 2 ? NM_AIR_BIND_BUFFER_CONSTANT : NM_AIR_BIND_BUFFER_DEVICE) &&
                 (i == 1 ? (b.access & NM_AIR_ACCESS_WRITE) : b.access == NM_AIR_ACCESS_READ);
        }
        ok = ok && r.bindings[2].buffer_size == sizeof(float);
    }
    if (!std::strcmp(argv[2], "exchange_waves") || !std::strcmp(argv[2], "exchange_waves_wide")) {
        const auto waves = (r.flags & NM_AIR_REFL_CS_WAVES_MASK) >> NM_AIR_REFL_CS_WAVES_SHIFT;
        const bool wide = !std::strcmp(argv[2], "exchange_waves_wide");
        ok = ok && waves >= (wide ? 4u : 8u) && waves < 16 && !(waves % 2) &&
             (waves / 2) * r.full_reg_footprint <= 96 && !r.pvtmem_size_bytes;
    }
    if (!std::strcmp(argv[2], "colored_vertex")) ok = ok && r.stage == NM_AIR_STAGE_VERTEX && r.binding_count == 2;
    if (!std::strcmp(argv[2], "colored_fragment")) ok = ok && r.stage == NM_AIR_STAGE_FRAGMENT && !r.binding_count;
    if (!std::strcmp(argv[2], "feedback_fragment")) {
        ok = ok && r.fb_fetch_mask == 1 && r.binding_count == 1 &&
             r.bindings[0].kind == NM_AIR_BIND_FRAMEBUFFER_FETCH && r.bindings[0].desc_slot == 192;
    }
    if (!std::strcmp(argv[2], "solid_fragment")) {
        ok = ok && r.fs_mrt_written_mask == 1 && (r.fs_mrt_regid[0] & 255) != NM_AIR_INVALID_REGID &&
             !std::strstr(sh.disasm_utf8, "alias.rt");
    }
    if (ok) {
        std::printf("%s chip=%08x stage=%u nir=%zu code=%zu binary=%zu flags=%08x constlen=%u "
                    "local=%u,%u,%u regid=%u wgid=%u bindings=%u\n",
                    argv[2], r.chip_id, r.stage, sh.nir_bytes, code, sh.ir3_byte_count, r.flags,
                    r.constlen_vec4s, r.local_size[0], r.local_size[1], r.local_size[2],
                    r.cs_local_id_regid, r.cs_wgid_constid, r.binding_count);
        for (uint32_t i = 0; i < r.binding_count; ++i) {
            const NmAirBinding &b = r.bindings[i];
            std::printf("  %s index=%u kind=%u access=%u set=%u slot=%u size=%u\n",
                        b.name, b.metal_index, b.kind, b.access, b.desc_set, b.desc_slot, b.buffer_size);
        }
        // Only sizedwords is executable; the uploaded binary also includes the
        // compiler's alignment padding and any appended constant data.
        auto save = [&](const std::string &path, size_t length) {
            std::ofstream out(path, std::ios::binary);
            out.write(reinterpret_cast<const char *>(sh.ir3_bytes), length);
            out.close();
            return out.good();
        };
        ok = save(argv[3], code) && save(std::string(argv[3]) + ".bin", sh.ir3_byte_count);
    } else {
        std::fprintf(stderr, "%s: status=%d, %s\n", argv[2], st,
                     sh.error_detail_utf8 ? sh.error_detail_utf8 : "invalid compiler result");
    }
    nm_air_shader_free(&sh);
    nm_air_compiler_destroy(compiler);
    if (st == NM_AIR_ERR_FUNCTION_NOT_FOUND) return 3;
    return ok ? 0 : 1;
}
