// SPDX-License-Identifier: MIT
// Host differential check against Mesa 85fda3b36405 fdl6_layout_image, not a GPU test.
#include <stdio.h>
#include <stdlib.h>
#include "fd6_hw.h"
#include "freedreno_layout.h"
#include "pm4_a830/descriptors_a830.h"

struct pixel { uint16_t nm; enum pipe_format pipe; };
static const struct pixel formats[] = {
    {NM_FMT_RG8_UNORM, PIPE_FORMAT_R8G8_UNORM}, {NM_FMT_R16_FLOAT, PIPE_FORMAT_R16_FLOAT},
    {NM_FMT_DEPTH16_UNORM, PIPE_FORMAT_Z16_UNORM}, {NM_FMT_DEPTH32_FLOAT, PIPE_FORMAT_Z32_FLOAT},
    {NM_FMT_BGRA8_UNORM, PIPE_FORMAT_B8G8R8A8_UNORM}, {NM_FMT_RGBA16_FLOAT, PIPE_FORMAT_R16G16B16A16_FLOAT},
    {NM_FMT_RGBA32_FLOAT, PIPE_FORMAT_R32G32B32A32_FLOAT}, {NM_FMT_R8_UNORM, PIPE_FORMAT_R8_UNORM},
    {NM_FMT_STENCIL8, PIPE_FORMAT_S8_UINT}, {NM_FMT_DEPTH32_FLOAT_STENCIL8, PIPE_FORMAT_Z32_FLOAT},
};
static const unsigned dims[][2] = {{1,1}, {15,17}, {16,17}, {17,33}, {63,63}, {64,64}, {65,65},
    {127,129}, {129,127}, {257,4097}, {1025,1027}, {1904,3040}, {3392,2400}};
#define CHECK(cond) do { if (!(cond)) { fprintf(stderr,"%s:%d: %s format=%u %ux%u samples=%u mips=%u\n", \
    __FILE__, __LINE__, #cond, fmt.nm, p.width0, p.height0, p.nr_samples, p.mip_levels); return 1; } } while (0)

int main(void) {
    const struct fd_dev_id id = {.chip_id = NM_ADRENO830_CHIP_ID_KGSL};
    const struct fd_dev_info *info = fd_dev_info_raw(&id);
    if (!info || fd_dev_gen(&id) != 8) return 2;
    unsigned count = 0, tiled = 0;
    for (unsigned f = 0; f < sizeof formats / sizeof *formats; ++f) {
        const struct pixel fmt = formats[f];
        for (unsigned d = 0; d < sizeof dims / sizeof *dims; ++d)
        for (unsigned s = 1; s <= 4; s *= 2)
        for (unsigned levels = 1; levels <= 4; levels += 3) {
            struct fdl_image_params p = {.format=fmt.pipe, .width0=dims[d][0], .height0=dims[d][1],
                .nr_samples=s, .depth0=1, .array_size=2, .mip_levels=levels, .tile_mode=TILE6_3, .ubwc=true};
            struct fdl_layout layout;
            uint32_t desc[16];
            NmA830TextureDescParams tex = {.gpu_va=0x20000000, .width=p.width0, .height=p.height0,
                .depth_or_layers=p.array_size, .sample_count=s, .mip_levels=levels,
                .pixel_format=fmt.nm, .tex_type=NM_A830_TEX_2D_ARRAY};
            if (levels == 1 && (fmt.nm == NM_FMT_DEPTH16_UNORM || fmt.nm == NM_FMT_DEPTH32_FLOAT ||
                                fmt.nm == NM_FMT_STENCIL8 || fmt.nm == NM_FMT_DEPTH32_FLOAT_STENCIL8)) {
                p.ubwc = false;
                CHECK(fdl6_layout_image(&layout, info, &p, NULL));
                NmA830Tiled63Layout t;
                CHECK(nm_a830_compute_tiled63_layout(p.width0,p.height0,fmt.nm,s,p.array_size,&t) == NM_EMIT_OK);
                uint64_t layer_size = layout.layer_size;
                if (fmt.nm == NM_FMT_DEPTH32_FLOAT_STENCIL8) {
                    struct fdl_layout stencil;
                    p.format = PIPE_FORMAT_S8_UINT;
                    CHECK(fdl6_layout_image(&stencil,info,&p,NULL));
                    layer_size += stencil.layer_size;
                }
                CHECK(t.pixel_pitch == layout.pitch0 && t.layer_size == layer_size);
                CHECK(t.total_bo_bytes == layer_size * p.array_size);
                tex.stride_bytes = t.pixel_pitch;
                tex.array_pitch_bytes = t.layer_size;
                tex.layout = NM_LAYOUT_TILED_6_3;
                CHECK(nm_a830_pack_texture_descriptor(&tex,desc) == NM_EMIT_OK);
                CHECK((desc[6] & A8XX_TEX_MEMOBJ_6_MIN_LINE_OFFSET__MASK) == A8XX_TEX_MEMOBJ_6_MIN_LINE_OFFSET(layout.pitchalign-6));
                CHECK(desc[7] == A8XX_TEX_MEMOBJ_7_ARRAY_SLICE_OFFSET(layer_size));
                ++tiled;
                p.ubwc = true;
            }
            if (fmt.nm == NM_FMT_STENCIL8 || fmt.nm == NM_FMT_DEPTH32_FLOAT_STENCIL8 ||
                (levels > 1 && p.width0 < 8)) continue;
            CHECK(fdl6_layout_image(&layout,info,&p,NULL));
            NmA830Ubwc5Layout u;
            const NmEmitStatus rc = nm_a830_compute_ubwc5_layout(p.width0,p.height0,fmt.nm,s,levels,p.array_size,&u);
            if (!layout.ubwc) {
                CHECK(rc == NM_EMIT_ERR_UNSUPPORTED_FEATURE);
                continue;
            }
            CHECK(rc == NM_EMIT_OK);
            uint32_t w, h;
            fdl6_get_ubwc_blockwidth(&layout, &w, &h);
            CHECK(u.block_width == w && u.block_height == h);
            CHECK(u.pixel_pitch == layout.pitch0 && u.pitchalign_shift == layout.pitchalign);
            CHECK(u.flag_pitch == fdl_ubwc_pitch(&layout,0));
            CHECK(u.flag_layer_size == layout.ubwc_layer_size);
            CHECK(u.pixel_layer_size == layout.layer_size);
            CHECK(u.pixel_offset == layout.slices[0].offset && u.total_bo_bytes == layout.size);
            tex.stride_bytes = u.pixel_pitch;
            tex.array_pitch_bytes = 0;
            tex.layout = NM_LAYOUT_UBWC_4;
            CHECK(nm_a830_pack_texture_descriptor(&tex,desc) == NM_EMIT_OK);
            CHECK(desc[0] == tex.gpu_va + layout.slices[0].offset);
            CHECK(desc[6] == (A8XX_TEX_MEMOBJ_6_MIN_LINE_OFFSET(layout.pitchalign-6) |
                A8XX_TEX_MEMOBJ_6_TEX_LINE_OFFSET(layout.pitch0 * 8) | A8XX_TEX_MEMOBJ_6_MIPLVLS(levels-1)));
            CHECK(desc[7] == A8XX_TEX_MEMOBJ_7_ARRAY_SLICE_OFFSET(layout.layer_size));
            CHECK((desc[8] & A8XX_TEX_MEMOBJ_8_FLAG_ARRAY_PITCH__MASK) == A8XX_TEX_MEMOBJ_8_FLAG_ARRAY_PITCH(layout.ubwc_layer_size));
            ++count;
        }
    }
    const struct pixel fmt = {NM_FMT_YCBCR_420V, PIPE_FORMAT_R8_G8B8_420_UNORM};
    const struct fdl_image_params p = {.width0=64, .height0=32, .nr_samples=1, .mip_levels=1};
    uint32_t words[16];
    NmA830TextureDescParams v = {.gpu_va=0x20000000, .plane1_gpu_va=0x21000000,
        .width=p.width0, .height=p.height0, .stride_bytes=64, .plane1_stride_bytes=64,
        .tex_type=NM_A830_TEX_2D, .chroma_midpoint_x=1, .chroma_midpoint_y=1};
    CHECK(nm_a830_pack_texture_descriptor(&v,words) == NM_EMIT_ERR_UNSUPPORTED_FEATURE);
    v.pixel_format = fmt.nm;
    CHECK(nm_a830_pack_texture_descriptor(&v,words) == NM_EMIT_OK);
    CHECK(words[7] == (A8XX_TEX_MEMOBJ_7_UV_OFFSET_H(0.25f) | A8XX_TEX_MEMOBJ_7_UV_OFFSET_V(0.25f)));
    v.plane1_stride_bytes = 65536;
    CHECK(nm_a830_pack_texture_descriptor(&v,words) == NM_EMIT_ERR_BOUNDS_OVERFLOW);
    v.pixel_format = NM_FMT_DEPTH16_UNORM;
    CHECK(nm_a830_pack_texture_descriptor(&v,words) == NM_EMIT_ERR_UNSUPPORTED_FEATURE);
    v.layout = NM_LAYOUT_TILED_6_3;
    CHECK(nm_a830_pack_texture_descriptor(&v,words) == NM_EMIT_ERR_INVALID_ALIGNMENT);
    NmA830Tiled63Layout t;
    CHECK(nm_a830_compute_tiled63_layout(16384, 16384, NM_FMT_DEPTH32_FLOAT, 4, 1, &t) == NM_EMIT_ERR_BOUNDS_OVERFLOW);
    printf("Mesa FDL match: %u UBWC, %u tiled depth/stencil cases\n", count, tiled);
    return 0;
}
