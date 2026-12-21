// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "Adreno830Blit.h"

#include <algorithm>
#include <cstring>

namespace adreno830 {
namespace {
using IB = nm::pm4_a830::A830IbBuilder;
using Resource = NmResourceDescriptor;
constexpr uint32_t readAccess = 1, writeAccess = 2; // metal-plan/sync.rs
constexpr uint32_t maxDim = 16384;
constexpr uint64_t vaLimit = 1ull << 48;
constexpr auto invalid = NM_EMIT_ERR_INVALID_ARGUMENT;
constexpr auto bounds = NM_EMIT_ERR_BOUNDS_OVERFLOW;
constexpr auto unsupported = NM_EMIT_ERR_UNSUPPORTED_FEATURE;
constexpr auto alignment = NM_EMIT_ERR_INVALID_ALIGNMENT;
#define BLIT_TRY(expr) do { const auto status = (expr); if (status != NM_EMIT_OK) return status; } while (false)

constexpr uint32_t lo(uint64_t a) { return static_cast<uint32_t>(a); }
constexpr uint32_t hi(uint64_t a) { return static_cast<uint32_t>(a >> 32); }
constexpr uint64_t pack(uint32_t a, uint32_t b) { return a | (uint64_t(b) << 32); }
constexpr uint32_t alignUp(uint32_t n, uint32_t a) { return (n + a - 1) & ~(a - 1); }
constexpr bool linear(uint16_t layout) {
    return layout == NM_LAYOUT_LINEAR || layout == NM_LAYOUT_SCANOUT_LINEAR;
}

bool contains(const Resource &r, uint64_t va, uint64_t n, uint32_t access) {
    const auto &g = r.gpu_addr;
    return (r.visibility.gpu_access_mask & access) == access && g.va && g.va < vaLimit &&
           g.size_bytes <= vaLimit - g.va && va >= g.va && n && n <= g.size_bytes &&
           va - g.va <= g.size_bytes - n;
}

// Only call after contains() bounds both operands below vaLimit.
bool overlaps(uint64_t a, uint64_t n, uint64_t b, uint64_t m) {
    return a < b + m && b < a + n;
}

bool isTexture(const Resource &r) {
    return r.token.kind == NM_RES_TEXTURE_2D || r.token.kind == NM_RES_TEXTURE_VIEW ||
           r.token.kind == NM_RES_EXTERNAL_IOSURFACE || r.token.kind == NM_RES_EXTERNAL_DMABUF;
}

struct Format {
    a6xx_format hw;
    uint32_t cpp;
    a6xx_2d_ifmt intermediate;
    a6xx_sp_a2d_output_ifmt_type output = OUTPUT_IFMT_2D_FLOAT;
    a3xx_color_swap swap = WZYX;
};

// Mesa 85fda3b fd6_format_table.c and tu_clear_blit.cc:format_to_ifmt.
constexpr Format format(uint16_t id) {
    switch (id) {
    case NM_FMT_A8_UNORM: return {FMT6_A8_UNORM, 1, R2D_UNORM8};
    case NM_FMT_R8_UNORM: return {FMT6_8_UNORM, 1, R2D_UNORM8};
    case NM_FMT_R8_SNORM: return {FMT6_8_SNORM, 1, R2D_UNORM8};
    case NM_FMT_STENCIL8:
    case NM_FMT_R8_UINT: return {FMT6_8_UINT, 1, R2D_INT8, OUTPUT_IFMT_2D_UINT};
    case NM_FMT_R8_SINT: return {FMT6_8_SINT, 1, R2D_INT8, OUTPUT_IFMT_2D_SINT};
    case NM_FMT_RG8_UNORM: return {FMT6_8_8_UNORM, 2, R2D_UNORM8};
    case NM_FMT_RG8_SNORM: return {FMT6_8_8_SNORM, 2, R2D_UNORM8};
    case NM_FMT_RG8_UINT: return {FMT6_8_8_UINT, 2, R2D_INT8, OUTPUT_IFMT_2D_UINT};
    case NM_FMT_RG8_SINT: return {FMT6_8_8_SINT, 2, R2D_INT8, OUTPUT_IFMT_2D_SINT};
    case NM_FMT_RGBA8_UNORM: return {FMT6_8_8_8_8_UNORM, 4, R2D_UNORM8};
    case NM_FMT_RGBA8_UNORM_SRGB: return {FMT6_8_8_8_8_UNORM, 4, R2D_UNORM8_SRGB};
    case NM_FMT_RGBA8_SNORM: return {FMT6_8_8_8_8_SNORM, 4, R2D_UNORM8};
    case NM_FMT_RGBA8_UINT: return {FMT6_8_8_8_8_UINT, 4, R2D_INT8, OUTPUT_IFMT_2D_UINT};
    case NM_FMT_RGBA8_SINT: return {FMT6_8_8_8_8_SINT, 4, R2D_INT8, OUTPUT_IFMT_2D_SINT};
    case NM_FMT_BGRA8_UNORM: return {FMT6_8_8_8_8_UNORM, 4, R2D_UNORM8, OUTPUT_IFMT_2D_FLOAT, WXYZ};
    case NM_FMT_BGRA8_UNORM_SRGB: return {FMT6_8_8_8_8_UNORM, 4, R2D_UNORM8_SRGB, OUTPUT_IFMT_2D_FLOAT, WXYZ};
    case NM_FMT_RGB10A2_UNORM: return {FMT6_10_10_10_2_UNORM_DEST, 4, R2D_FLOAT16};
    case NM_FMT_BGR10A2_UNORM: return {FMT6_10_10_10_2_UNORM_DEST, 4, R2D_FLOAT16, OUTPUT_IFMT_2D_FLOAT, WXYZ};
    case NM_FMT_RG11B10_FLOAT: return {FMT6_11_11_10_FLOAT, 4, R2D_FLOAT16};
    case NM_FMT_DEPTH16_UNORM:
    case NM_FMT_R16_UNORM: return {FMT6_16_UNORM, 2, R2D_FLOAT32};
    case NM_FMT_R16_FLOAT: return {FMT6_16_FLOAT, 2, R2D_FLOAT16};
    case NM_FMT_R16_UINT: return {FMT6_16_UINT, 2, R2D_INT16, OUTPUT_IFMT_2D_UINT};
    case NM_FMT_R16_SINT: return {FMT6_16_SINT, 2, R2D_INT16, OUTPUT_IFMT_2D_SINT};
    case NM_FMT_RG16_UNORM: return {FMT6_16_16_UNORM, 4, R2D_FLOAT32};
    case NM_FMT_RG16_FLOAT: return {FMT6_16_16_FLOAT, 4, R2D_FLOAT16};
    case NM_FMT_RG16_UINT: return {FMT6_16_16_UINT, 4, R2D_INT16, OUTPUT_IFMT_2D_UINT};
    case NM_FMT_RG16_SINT: return {FMT6_16_16_SINT, 4, R2D_INT16, OUTPUT_IFMT_2D_SINT};
    case NM_FMT_RGBA16_UNORM: return {FMT6_16_16_16_16_UNORM, 8, R2D_FLOAT32};
    case NM_FMT_RGBA16_FLOAT: return {FMT6_16_16_16_16_FLOAT, 8, R2D_FLOAT16};
    case NM_FMT_RGBA16_UINT: return {FMT6_16_16_16_16_UINT, 8, R2D_INT16, OUTPUT_IFMT_2D_UINT};
    case NM_FMT_RGBA16_SINT: return {FMT6_16_16_16_16_SINT, 8, R2D_INT16, OUTPUT_IFMT_2D_SINT};
    case NM_FMT_DEPTH32_FLOAT:
    case NM_FMT_R32_FLOAT: return {FMT6_32_FLOAT, 4, R2D_FLOAT32};
    case NM_FMT_R32_UINT: return {FMT6_32_UINT, 4, R2D_INT32, OUTPUT_IFMT_2D_UINT};
    case NM_FMT_R32_SINT: return {FMT6_32_SINT, 4, R2D_INT32, OUTPUT_IFMT_2D_SINT};
    case NM_FMT_RG32_FLOAT: return {FMT6_32_32_FLOAT, 8, R2D_FLOAT32};
    case NM_FMT_RG32_UINT: return {FMT6_32_32_UINT, 8, R2D_INT32, OUTPUT_IFMT_2D_UINT};
    case NM_FMT_RG32_SINT: return {FMT6_32_32_SINT, 8, R2D_INT32, OUTPUT_IFMT_2D_SINT};
    case NM_FMT_RGBA32_FLOAT: return {FMT6_32_32_32_32_FLOAT, 16, R2D_FLOAT32};
    case NM_FMT_RGBA32_UINT: return {FMT6_32_32_32_32_UINT, 16, R2D_INT32, OUTPUT_IFMT_2D_UINT};
    case NM_FMT_RGBA32_SINT: return {FMT6_32_32_32_32_SINT, 16, R2D_INT32, OUTPUT_IFMT_2D_SINT};
    default: return {FMT6_NONE, 0, R2D_UNORM8};
    }
}

struct Surface {
    uint64_t va;
    uint32_t width, height, pitch;
    a6xx_tile_mode tile = TILE6_LINEAR;
    uint64_t flags = 0;
    uint32_t flagPitch = 0, flagLayer = 0;
    uint64_t span = 0;
};

NmEmitStatus validateSurface(const Resource &r, Surface &s, Format f, uint32_t access) {
    if (!isTexture(r) || !s.width || !s.height || s.width > maxDim || s.height > maxDim ||
        s.width > r.width || s.height > r.height || s.pitch < s.width * f.cpp) return invalid;
    if (!f.cpp) return unsupported;
    if (s.va == r.gpu_addr.va && (s.width != r.width || s.height != r.height || s.pitch != r.stride_bytes))
        return invalid;
    if (linear(r.layout)) {
        s.span = uint64_t(s.height - 1) * s.pitch + s.width * f.cpp;
    } else {
        if (s.va & 4095) return alignment;
        s.tile = TILE6_3;
        if (r.layout == NM_LAYOUT_UBWC_4) {
            // Frozen ABI layout tag; the Gen8 allocation includes the UBWC5 flag prefix.
            if ((r.visibility.capability_flags & (NM_VIS_UBWC_APPROVED_BY_BACKEND | NM_VIS_EXTERNAL_SHARED)) !=
                NM_VIS_UBWC_APPROVED_BY_BACKEND || s.va != r.gpu_addr.va) return unsupported;
            NmA830Ubwc5Layout u{};
            BLIT_TRY(nm_a830_compute_ubwc5_layout(s.width, s.height, r.pixel_format, 1, 1, 1, &u));
            if (s.pitch != u.pixel_pitch || f.cpp != u.cpp) return invalid;
            s.span = u.total_bo_bytes;
            s.flags = s.va;
            s.flagPitch = u.flag_pitch;
            s.flagLayer = u.flag_layer_size;
            if (!contains(r, s.va, s.span, access)) return bounds;
            s.va += u.pixel_offset;
            return NM_EMIT_OK;
        }
        if (r.layout != NM_LAYOUT_TILED_6_3) return unsupported;
        // fd6_layout.c: byte and two-channel 8-bit formats use narrow tiles.
        const bool narrow = f.cpp == 1 || (r.pixel_format >= NM_FMT_RG8_UNORM && r.pixel_format <= NM_FMT_RG8_SINT);
        const uint32_t pitchAlign = narrow ? 128 : 64 * std::max(f.cpp, 4u);
        if (s.pitch != alignUp(s.width * f.cpp, pitchAlign)) return invalid;
        s.span = (uint64_t(s.pitch) * alignUp(s.height, narrow ? 32 : 16) + 4095) & ~4095ull;
    }
    return contains(r, s.va, s.span, access) ? NM_EMIT_OK : bounds;
}

struct Rect { uint32_t x, y, width, height; };

// A2D is a sysmem CCU writer. Re-establish the cache partition after GMEM passes.
NmEmitStatus begin2D(IB &ib) {
    BLIT_TRY(ib.emit_barrier(true, true, true));
    const auto c = nm::pm4_a830::compute_a830_gmem_cache_config(false);
    BLIT_TRY(ib.emit_reg32(RB_CCU_CACHE_CNTL(A8XX, .depth_cache_size = c.depth_cache_fraction,
        .depth_offset = c.depth_ccu_offset, .color_cache_size = c.color_cache_fraction,
        .color_offset = c.color_ccu_offset)));
    return ib.emit_set_marker(RM6_BLIT2DSCALE);
}

// The TP consumes the same packed flag pitch as the RB (tu_cs_image_flag_ref),
// including the array stride supplied in dwords, not bytes.
NmEmitStatus emitFlags(IB &ib, const Surface &s, fd_reg_pair base) {
    const auto p = A6XX_RB_A2D_DEST_FLAG_BUFFER_PITCH(.pitch = s.flagPitch, .array_pitch = s.flagLayer >> 2);
    const uint32_t words[] = {lo(s.flags), hi(s.flags), lo(p.value)};
    return ib.emit_pkt4(base.reg, words, 3);
}

NmEmitStatus raster(IB &ib, Format f, const Surface &dst, Rect d, const Surface *src,
                    Rect s, const uint32_t *clear, bool filter = false) {
    const bool solid = clear != nullptr;
    const bool srgb = f.intermediate == R2D_UNORM8_SRGB;
    const bool packed10 = f.hw == FMT6_10_10_10_2_UNORM_DEST;
    if ((dst.va | dst.pitch) & 63 || (src && ((src->va | src->pitch) & 63))) return alignment;
    if (dst.pitch >= (1u << 22) || (src && src->pitch >= (1u << 21))) return bounds;
    // Pinned Turnip r2d_setup_common: CP_BLIT scale, not raw copy or shader blit.
    BLIT_TRY(ib.emit_reg32(A6XX_RB_A2D_PIXEL_CNTL(.pixel_op = PIXEL_OP_DISABLED,
        .color_src_factor = FACTOR_ZERO, .color_dst_factor = FACTOR_ZERO,
        .alpha_src_factor = FACTOR_ZERO, .alpha_dst_factor = FACTOR_ZERO)));
    BLIT_TRY(ib.emit_reg32(A6XX_RB_A2D_BLT_CNTL(.solid_color = solid, .color_format = f.hw,
        .mask = 15, .ifmt = f.intermediate)));
    BLIT_TRY(ib.emit_reg32(GRAS_A2D_BLT_CNTL(A8XX, .solid_color = solid, .color_format = f.hw,
        .mask = 15, .ifmt = f.intermediate)));
    BLIT_TRY(ib.emit_reg32(TPL1_A2D_BLT_CNTL(A8XX, .raw_copy = false, .type = A6XX_TEX_2D)));
    BLIT_TRY(ib.emit_reg32(SP_A2D_OUTPUT_INFO(A8XX,
        .half_precision = f.intermediate == R2D_FLOAT16 && !packed10, .ifmt_type = f.output,
        .color_format = packed10 ? FMT6_16_16_16_16_FLOAT : f.hw, .srgb = srgb, .mask = 15)));
    const auto dest = A6XX_RB_A2D_DEST_BUFFER_INFO(.color_format = f.hw, .tile_mode = dst.tile,
        .color_swap = dst.tile == TILE6_LINEAR ? f.swap : WZYX, .flags = dst.flags != 0, .srgb = srgb);
    const uint32_t dw[] = {lo(dest.value), lo(dst.va), hi(dst.va), lo(A6XX_RB_A2D_DEST_BUFFER_PITCH(.rb_a2d_dest_buffer_pitch = dst.pitch).value)};
    BLIT_TRY(ib.emit_pkt4(dest.reg, dw, 4));
    if (dst.flags) BLIT_TRY(emitFlags(ib, dst, pack_A6XX_RB_A2D_DEST_FLAG_BUFFER_BASE({})));
    if (solid) {
        BLIT_TRY(ib.emit_pkt4(REG_A6XX_RB_A2D_CLEAR_COLOR_DW0, clear, 4));
    } else {
        const auto info = TPL1_A2D_SRC_TEXTURE_INFO(A8XX,
            .color_format = packed10 ? FMT6_10_10_10_2_UNORM : f.hw, .tile_mode = src->tile,
            .color_swap = src->tile == TILE6_LINEAR ? f.swap : WZYX, .flags = src->flags != 0,
            .srgb = srgb, .filter = filter, .unk20 = true, .unk22 = true);
        const auto size = TPL1_A2D_SRC_TEXTURE_SIZE(A8XX, .width = src->width, .height = src->height);
        const uint32_t sw[] = {lo(info.value), lo(size.value), lo(src->va), hi(src->va),
                               lo(TPL1_A2D_SRC_TEXTURE_PITCH(A8XX, .pitch = src->pitch).value)};
        BLIT_TRY(ib.emit_pkt4(info.reg, sw, 5));
        if (src->flags) BLIT_TRY(emitFlags(ib, *src, __TPL1_A2D_SRC_TEXTURE_FLAG_BASE<A8XX>({})));
        BLIT_TRY(ib.emit_reg32(GRAS_A2D_SRC_XMIN(A8XX, .gras_a2d_src_xmin = int32_t(s.x))));
        BLIT_TRY(ib.emit_reg32(GRAS_A2D_SRC_XMAX(A8XX, .gras_a2d_src_xmax = int32_t(s.x + s.width - 1))));
        BLIT_TRY(ib.emit_reg32(GRAS_A2D_SRC_YMIN(A8XX, .gras_a2d_src_ymin = int32_t(s.y))));
        BLIT_TRY(ib.emit_reg32(GRAS_A2D_SRC_YMAX(A8XX, .gras_a2d_src_ymax = int32_t(s.y + s.height - 1))));
    }
    BLIT_TRY(ib.emit_reg32(GRAS_A2D_DEST_TL(A8XX, .x = d.x, .y = d.y)));
    BLIT_TRY(ib.emit_reg32(GRAS_A2D_DEST_BR(A8XX, .x = d.x + d.width - 1, .y = d.y + d.height - 1)));
    const uint32_t op = CP_BLIT_0_OP(BLIT_OP_SCALE);
    return ib.emit_pkt7(CP_BLIT, &op, 1);
}

NmEmitStatus cpCopy(IB &ib, uint64_t src, uint64_t dst, uint64_t bytes) {
    // CP_MEMCPY differs from CP_MEM_TO_MEM in BOTH order and length semantics.
    while (bytes) {
        const auto n = uint32_t(std::min<uint64_t>(bytes, 1u << 20));
        const uint32_t words[] = {CP_MEMCPY_0_DWORDS(n / 4), lo(src), hi(src), lo(dst), hi(dst)};
        BLIT_TRY(ib.emit_pkt7(CP_MEMCPY, words, 5));
        src += n;
        dst += n;
        bytes -= n;
    }
    return NM_EMIT_OK;
}

NmEmitStatus buffers(IB &ib, const NmCommandRecord &cmd, const Resource *res, uint32_t count) {
    const auto &a = cmd.inline_args;
    const bool fill = cmd.opcode == NM_CMD_BLIT_FILL_BUFFER;
    if ((!fill && (a[3] >= count || a[4] >= count)) || (fill && a[2] > UINT32_MAX)) return invalid;
    const auto &dst = res[fill ? cmd.resource_start : a[4]];
    uint64_t va = fill ? a[0] : a[1], bytes = fill ? a[1] : a[2];
    if (dst.token.kind != NM_RES_BUFFER || !contains(dst, va, bytes, writeAccess)) return bounds;
    if (!fill) {
        const auto &src = res[a[3]];
        if (src.token.kind != NM_RES_BUFFER || !contains(src, a[0], bytes, readAccess)) return bounds;
        if (overlaps(a[0], bytes, va, bytes)) return invalid;
        // Turnip copy_buffer: use 16-byte integer texels for bulk transfers.
        // Restrict the fast path to whole cache lines (no CCU partial writes).
        // Amortize the A2D setup over at least a page; leave small copies on CP.
        if (bytes >= 4096 && !((a[0] | va | bytes) & 63)) {
            constexpr auto f = format(NM_FMT_RGBA32_UINT);
            uint64_t from = a[0];
            BLIT_TRY(begin2D(ib));
            while (bytes) {
                const auto width = uint32_t(std::min<uint64_t>(maxDim, bytes / f.cpp));
                const auto pitch = width * f.cpp;
                const auto rows = uint32_t(std::min<uint64_t>(maxDim, bytes / pitch));
                const Surface read{from, width, rows, pitch};
                const Surface write{va, width, rows, pitch};
                const Rect rect{0, 0, width, rows};
                BLIT_TRY(raster(ib, f, write, rect, &read, rect, nullptr));
                const uint64_t used = uint64_t(pitch) * rows;
                from += used;
                va += used;
                bytes -= used;
            }
            return NM_EMIT_OK;
        }
        if ((a[0] | va | bytes) & 3) {
            // Metal's copyFromBuffer accepts byte ranges. CP_MEMCPY has no
            // byte mask: use Turnip's R8 single-row path without rounding up.
            uint64_t from = a[0];
            if ((from & ~63ull) < src.gpu_addr.va || (va & ~63ull) < dst.gpu_addr.va) return alignment;
            BLIT_TRY(begin2D(ib));
            while (bytes) {
                const uint32_t sx = from & 63, dx = va & 63;
                const auto width = uint32_t(std::min<uint64_t>(bytes, maxDim - std::max(sx, dx)));
                const Surface read{from & ~63ull, sx + width, 1, 0};
                const Surface write{va & ~63ull, dx + width, 1, 0};
                BLIT_TRY(raster(ib, format(NM_FMT_R8_UNORM), write, {dx, 0, width, 1},
                                &read, {sx, 0, width, 1}, nullptr));
                from += width;
                va += width;
                bytes -= width;
            }
            return NM_EMIT_OK;
        }
        // CP reads do not implicitly wait for earlier GPU-side cache events on
        // Gen8 (Mesa tu_cmd_buffer.cc:6112-6136). Drain the producer before CP_MEMCPY.
        BLIT_TRY(ib.emit_barrier(true, true, true));
        BLIT_TRY(ib.emit_pkt7(CP_WAIT_FOR_ME, nullptr, 0));
        return cpCopy(ib, a[0], va, bytes);
    }
    if ((va | bytes) & 3) return alignment;
    const uint32_t color[] = {lo(a[2]), 0, 0, 0};
    // Inline small fills and any unaligned prefix. Large fills must not expand
    // into an IB proportional to the size of the destination allocation.
    const uint32_t prefix = bytes <= 256 ? lo(bytes) : lo(-va) & 63;
    if (prefix) {
        uint32_t data[66];
        data[0] = lo(va);
        data[1] = hi(va);
        std::fill_n(data + 2, prefix / 4, color[0]);
        BLIT_TRY(ib.emit_pkt7(CP_MEM_WRITE, data, 2 + prefix / 4));
        va += prefix;
        bytes -= prefix;
        if (!bytes) return NM_EMIT_OK;
    }
    BLIT_TRY(begin2D(ib));
    while (bytes) {
        const auto width = uint32_t(std::min<uint64_t>(maxDim, bytes / 4));
        const auto rows = uint32_t(std::min<uint64_t>(maxDim, bytes / (4 * width)));
        const Surface dstView{va, width, rows, alignUp(width * 4, 64)};
        BLIT_TRY(raster(ib, format(NM_FMT_R32_UINT), dstView, {0, 0, width, rows}, nullptr, {}, color));
        const uint64_t used = uint64_t(width) * rows * 4;
        va += used;
        bytes -= used;
    }
    return NM_EMIT_OK;
}

// A pass can write a texture and read it back through a distinct view token.
// The PM4 transfer is identical only if the entire address, visibility and
// geometry contract agrees. Keep both leases and reject ambiguous matches.
bool sameSurface(const Resource &a, const Resource &b) {
    return (a.token.kind == NM_RES_TEXTURE_VIEW || b.token.kind == NM_RES_TEXTURE_VIEW) &&
           a.gpu_addr.va == b.gpu_addr.va && a.gpu_addr.size_bytes == b.gpu_addr.size_bytes &&
           a.gpu_addr.address_space_generation == b.gpu_addr.address_space_generation &&
           a.gpu_addr.flags == b.gpu_addr.flags && a.gpu_addr.align_bytes == b.gpu_addr.align_bytes &&
           a.width == b.width && a.height == b.height && a.stride_bytes == b.stride_bytes &&
           a.layout == b.layout && a.pixel_format == b.pixel_format &&
           a.visibility.coherency_mode == b.visibility.coherency_mode &&
           a.visibility.cpu_access_mask == b.visibility.cpu_access_mask &&
           a.visibility.gpu_access_mask == b.visibility.gpu_access_mask &&
           a.visibility.capability_flags == b.visibility.capability_flags;
}

NmEmitStatus textureCopy(IB &ib, const NmCommandRecord &cmd, const Resource *res, uint32_t count) {
    const auto &a = cmd.inline_args;
    const uint32_t w = lo(a[2]), h = hi(a[2]);
    if (!w || !h) return invalid;
    const Resource *pair[2]{};
    for (uint32_t i = 0; i < count; ++i) {
        const auto &r = res[i];
        if (!isTexture(r)) continue;
        for (unsigned k = 0; k < 2; ++k) {
            if (r.gpu_addr.va != a[k] || r.stride_bytes != uint32_t(a[3] >> (32 * k)) ||
                r.pixel_format != uint16_t(a[4] >> (16 * k)) || r.layout != uint16_t(a[4] >> (32 + 16 * k))) continue;
            if (pair[k] && !sameSurface(*pair[k], r)) return invalid;
            if (!pair[k] || r.token.kind != NM_RES_TEXTURE_VIEW) pair[k] = &r;
        }
    }
    if (!pair[0] || !pair[1]) return invalid;
    if (pair[0]->pixel_format != pair[1]->pixel_format) return unsupported;
    const Format f = format(pair[0]->pixel_format);
    Surface views[2]{};
    for (unsigned k = 0; k < 2; ++k) {
        const auto &r = *pair[k];
        if (w > r.width || h > r.height) return bounds;
        if (r.layout == NM_LAYOUT_UBWC_4 && (w != r.width || h != r.height)) return unsupported;
        views[k] = {a[k], r.width, r.height, r.stride_bytes};
        BLIT_TRY(validateSurface(r, views[k], f, k ? writeAccess : readAccess));
    }
    if (overlaps(a[0], views[0].span, a[1], views[1].span)) return invalid;
    const Rect rect{0, 0, w, h};
    BLIT_TRY(begin2D(ib));
    return raster(ib, f, views[1], rect, &views[0], rect, nullptr);
}

NmEmitStatus region(IB &ib, const NmBufferTextureCopyPayload &p, bool upload,
                    const Resource *res, uint32_t count) {
    const Format f = format(p.pixel_format);
    if (p.flags || !f.cpp) return unsupported;
    if (!p.copy_width || !p.copy_height || p.tex_width > maxDim || p.tex_height > maxDim ||
        uint64_t(p.origin_x) + p.copy_width > p.tex_width ||
        uint64_t(p.origin_y) + p.copy_height > p.tex_height) return bounds;
    const uint32_t row = p.copy_width * f.cpp;
    if (p.buf_bytes_per_row < row) return invalid;
    const uint64_t span = uint64_t(p.copy_height - 1) * p.buf_bytes_per_row + row;
    const Resource *texture = nullptr;
    const Resource *buffer = nullptr;
    for (uint32_t i = 0; i < count; ++i) {
        const auto &r = res[i];
        if (r.token.kind == NM_RES_BUFFER && contains(r, p.buf_va, span, upload ? readAccess : writeAccess))
            buffer = &r;
        if (isTexture(r) && r.layout == p.tex_layout && r.pixel_format == p.pixel_format &&
            contains(r, p.tex_va, p.tex_size_bytes, upload ? writeAccess : readAccess) &&
            r.gpu_addr.size_bytes - (p.tex_va - r.gpu_addr.va) == p.tex_size_bytes) {
            if (texture && !sameSurface(*texture, r)) return invalid;
            if (!texture || r.token.kind != NM_RES_TEXTURE_VIEW) texture = &r;
        }
    }
    if (!texture || !buffer) return bounds;
    Surface t{p.tex_va, p.tex_width, p.tex_height, p.tex_bytes_per_row};
    BLIT_TRY(validateSurface(*texture, t, f, upload ? writeAccess : readAccess));
    if (overlaps(p.tex_va, t.span, p.buf_va, span)) return invalid;
    const Rect tr{p.origin_x, p.origin_y, p.copy_width, p.copy_height};
    const Rect br{0, 0, p.copy_width, p.copy_height};
    if ((p.buf_va | p.buf_bytes_per_row | t.va | t.pitch) & 63) {
        // Linear rows can bypass the format converter entirely, including
        // arbitrary byte strides on a single row whose actual span is aligned.
        const uint64_t first = t.va + uint64_t(p.origin_y) * t.pitch + p.origin_x * f.cpp;
        if (t.tile == TILE6_LINEAR && !((first | p.buf_va | row) & 3) &&
            (p.copy_height == 1 || !((p.buf_bytes_per_row | t.pitch) & 3))) {
            BLIT_TRY(ib.emit_barrier(true, true, true));
            BLIT_TRY(ib.emit_pkt7(CP_WAIT_FOR_ME, nullptr, 0));
            const bool packed = t.pitch == row && p.buf_bytes_per_row == row;
            for (uint32_t y = 0; y < (packed ? 1 : p.copy_height); ++y) {
                const auto b = p.buf_va + uint64_t(y) * p.buf_bytes_per_row;
                const auto v = first + uint64_t(y) * t.pitch;
                BLIT_TRY(cpCopy(ib, upload ? b : v, upload ? v : b, packed ? span : row));
            }
            return NM_EMIT_OK;
        }
        if ((p.buf_va & ~63ull) < buffer->gpu_addr.va || ((t.va | t.pitch) & 63) || (p.buf_va % f.cpp) ||
            (p.copy_height > 1 && p.buf_bytes_per_row % f.cpp)) return alignment;
        // Turnip row path: rebase the linear buffer only. The texture retains
        // its full dimensions, metadata plane and absolute x/y coordinates.
        BLIT_TRY(begin2D(ib));
        for (uint32_t y = 0; y < p.copy_height; ++y) {
            for (uint32_t x = 0; x < p.copy_width;) {
                const uint64_t addr = p.buf_va + uint64_t(y) * p.buf_bytes_per_row + x * f.cpp;
                const uint32_t bx = (addr & 63) / f.cpp;
                const uint32_t w = std::min(p.copy_width - x, maxDim - bx);
                const Surface b{addr & ~63ull, bx + w, 1, alignUp((bx + w) * f.cpp, 64)};
                const Rect bRow{bx, 0, w, 1}, tRow{tr.x + x, tr.y + y, w, 1};
                BLIT_TRY(raster(ib, f, upload ? t : b, upload ? tRow : bRow,
                                upload ? &b : &t, upload ? bRow : tRow, nullptr));
                x += w;
            }
        }
        return NM_EMIT_OK;
    }
    const Surface b{p.buf_va, p.copy_width, p.copy_height, p.buf_bytes_per_row};
    BLIT_TRY(begin2D(ib));
    return raster(ib, f, upload ? t : b, upload ? tr : br, upload ? &b : &t, upload ? br : tr, nullptr);
}

NmEmitStatus mipmaps(IB &ib, const NmMipmapGenPayload &p, const Resource &r) {
    const auto f = format(p.pixel_format);
    if (p.flags || p.layout != NM_LAYOUT_LINEAR || p.pitchalign_shift != 6 || !f.cpp ||
        f.output != OUTPUT_IFMT_2D_FLOAT || p.pixel_format >= NM_FMT_DEPTH16_UNORM) return unsupported;
    if (!isTexture(r) || p.base_va != r.gpu_addr.va || p.total_size_bytes != r.gpu_addr.size_bytes ||
        r.layout != p.layout || r.pixel_format != p.pixel_format || p.width0 != r.width || p.height0 != r.height ||
        !p.width0 || !p.height0 || p.width0 > maxDim || p.height0 > maxDim || p.mip_levels < 2 ||
        p.mip_levels > std::bit_width(std::max(p.width0, p.height0)) || !p.array_layers || p.array_layers > 2048 ||
        p.pitch0 != (r.stride_bytes ? r.stride_bytes : alignUp(p.width0 * f.cpp, 64)) ||
        p.pitch0 < p.width0 * f.cpp || p.pitch0 >= (1u << 21)) return invalid;
    if ((p.base_va | p.pitch0) & 63) return alignment;
    // Match compute_linear_mip_layout_with_pitch0, including final row padding.
    Surface levels[15]{};
    uint64_t size = 0;
    for (unsigned l = 0; l < p.mip_levels; ++l) {
        const uint32_t h = std::max(1u, p.height0 >> l);
        const uint32_t pitch = alignUp(std::max(1u, p.pitch0 >> l), 64);
        levels[l] = {p.base_va + size, std::max(1u, p.width0 >> l), h, pitch};
        size += uint64_t(pitch) * (l + 1 == p.mip_levels ? alignUp(h, 4) : h);
    }
    if (((size + 4095) & ~4095ull) != p.layer_size_bytes ||
        !contains(r, p.base_va, uint64_t(p.layer_size_bytes) * p.array_layers, readAccess | writeAccess)) return bounds;
    BLIT_TRY(begin2D(ib));
    // Generate one level across all layers before the CCU -> TP dependency.
    for (unsigned l = 1; l < p.mip_levels; ++l) {
        if (l > 1) BLIT_TRY(ib.emit_barrier(true, true, true));
        auto src = levels[l - 1], dst = levels[l];
        for (unsigned layer = 0; layer < p.array_layers; ++layer) {
            BLIT_TRY(raster(ib, f, dst, {0, 0, dst.width, dst.height}, &src,
                            {0, 0, src.width, src.height}, nullptr, true));
            src.va += p.layer_size_bytes;
            dst.va += p.layer_size_bytes;
        }
    }
    return NM_EMIT_OK;
}
} // namespace

NmEmitStatus blit(IB &ib, const NmCommandRecord &cmd, const uint8_t *payload,
                  const Resource *resources, uint32_t resourceCount) {
    if (!resources || cmd.resource_start > resourceCount || cmd.resource_count > resourceCount - cmd.resource_start)
        return bounds;
    const auto &a = cmd.inline_args;
    const bool single = cmd.opcode == NM_CMD_BLIT_FILL_BUFFER || cmd.opcode == NM_CMD_BLIT_CLEAR_TEXTURE ||
                        cmd.opcode == NM_CMD_BLIT_GENERATE_MIPMAPS;
    // The Rust producer intentionally emits (0,0) for two-resource transfers:
    // indexed operands for buffers, packed metadata and relocated VAs otherwise.
    if (single ? cmd.resource_count != 1 : (cmd.resource_start || cmd.resource_count)) return invalid;
    switch (cmd.opcode) {
    case NM_CMD_BLIT_FILL_BUFFER:
    case NM_CMD_BLIT_COPY_BUFFER:
        if (cmd.payload_bytes) return invalid;
        return buffers(ib, cmd, resources, resourceCount);
    case NM_CMD_BLIT_COPY_TEXTURE:
        if (cmd.payload_bytes) return invalid;
        return textureCopy(ib, cmd, resources, resourceCount);
    case NM_CMD_BLIT_CLEAR_TEXTURE: {
        const auto &r = resources[cmd.resource_start];
        if (cmd.payload_bytes || a[0] != r.gpu_addr.va || a[1] != pack(r.width, r.height) ||
            a[2] != pack(r.stride_bytes, r.pixel_format | (uint32_t(r.layout) << 16))) return invalid;
        const Format f = format(r.pixel_format);
        Surface dst{a[0], r.width, r.height, r.stride_bytes};
        BLIT_TRY(validateSurface(r, dst, f, writeAccess));
        const uint32_t words[] = {lo(a[3]), hi(a[3]), lo(a[4]), hi(a[4])};
        BLIT_TRY(begin2D(ib));
        return raster(ib, f, dst, {0, 0, dst.width, dst.height}, nullptr, {}, words);
    }
    case NM_CMD_BLIT_COPY_BUFFER_TO_TEXTURE:
    case NM_CMD_BLIT_COPY_TEXTURE_TO_BUFFER: {
        NmBufferTextureCopyPayload p;
        if (!payload || cmd.payload_bytes != sizeof(p)) return invalid;
        std::memcpy(&p, payload, sizeof(p));
        if (a[0] != p.buf_va || a[1] != p.tex_va) return invalid;
        return region(ib, p, cmd.opcode == NM_CMD_BLIT_COPY_BUFFER_TO_TEXTURE, resources, resourceCount);
    }
    case NM_CMD_BLIT_GENERATE_MIPMAPS: {
        NmMipmapGenPayload p;
        if (!payload || cmd.payload_bytes != sizeof(p)) return invalid;
        std::memcpy(&p, payload, sizeof(p));
        if (a[0] != p.base_va || a[1] != pack(p.mip_levels, p.array_layers)) return invalid;
        return mipmaps(ib, p, resources[cmd.resource_start]);
    }
    default: return NM_EMIT_ERR_INVALID_COMMAND_OPCODE;
    }
}
#undef BLIT_TRY
} // namespace adreno830
