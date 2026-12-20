// SPDX-License-Identifier: BSD-2-Clause-Patent
// Replay the Core Animation generic compositor pair from the device's QuartzCore library.
#include "air_to_nir/air_to_nir_cabi.h"
#include "Sm8750GpuInputs.h"
#include <cstdio>
#include <fstream>
#include <iterator>
#include <vector>

static bool compile(NmAirCompiler *compiler, const std::vector<uint8_t> &lib, const char *name,
                    bool fragment, NmAirCompiledShader &shader) {
    NmAirFuncConstInfo *info = nullptr;
    uint32_t count = 0;
    if (nm_air_metallib_list_function_constants(lib.data(), lib.size(), name, &info, &count) != NM_AIR_OK)
        return false;
    std::vector<NmAirFuncConstValue> values(count);
    for (uint32_t i = 0; i < count; ++i) {
        values[i].index = info[i].index;
        values[i].type = info[i].type;
        values[i].data[0] = info[i].index == 0; // fc_generic
    }
    nm_air_metallib_free_function_constants(info);
    NmAirCompileRequest req{};
    req.metallib_bytes = lib.data();
    req.metallib_size = lib.size();
    req.function_name = name;
    req.flags = NM_AIR_FLAG_ALLOW_FP16 | NM_AIR_FLAG_BINDLESS | NM_AIR_FLAG_VERIFY_MTLB_SHA;
    if (fragment) req.flags |= NM_AIR_FLAG_FS_DESC_SET_1;
    req.func_constants = values.data();
    req.func_constant_count = count;
    const auto status = nm_air_compile(compiler, &req, &shader);
    std::fprintf(stderr, "%s status=%d constlen=%u %s\n", name, status, shader.reflection.constlen_vec4s,
                 shader.error_detail_utf8 ? shader.error_detail_utf8 : "");
    return status == NM_AIR_OK && shader.ir3_byte_count && shader.reflection.chip_id == SM8750_GPU_CHIP_ID;
}

int main(int argc, char **argv) {
    if (argc != 2) return 2;
    std::ifstream input(argv[1], std::ios::binary);
    std::vector<uint8_t> lib(std::istreambuf_iterator<char>{input}, {});
    NmAirCompiler *compiler = nullptr;
    if (lib.empty() || nm_air_compiler_create(SM8750_GPU_CHIP_ID, &compiler) != NM_AIR_OK) return 2;
    NmAirCompiledShader vs{}, fs{};
    NmAirVsFsLinkage link{};
    bool ok = compile(compiler, lib, "fixed_vert_lph_gen", false, vs) &&
              compile(compiler, lib, "fixed_frag_lph_cpf", true, fs);
    if (ok) {
        const auto status = nm_air_link_vs_fs(&vs.reflection, &fs.reflection, &link);
        std::fprintf(stderr, "QuartzCore VS/FS link=%d outputs=%u varying components=%u\n",
                     status, link.vs_out_count, link.num_nonpos_var);
        ok = status == NM_AIR_OK && link.vs_out_count && link.num_nonpos_var &&
             fs.reflection.fs_mrt_written_mask == 1 && vs.reflection.constlen_vec4s <= 256 &&
             fs.reflection.constlen_vec4s <= 256;
    }
    nm_air_shader_free(&fs);
    nm_air_shader_free(&vs);
    nm_air_compiler_destroy(compiler);
    return ok ? 0 : 1;
}
