// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "Adreno830Draw.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <span>

// The compiler can replay a render pass only once. A full-panel RGBA target
// exceeds A830_GMEM_BYTES even before the CCU and vertex partitions.
extern "C" bool nm_a830_single_tile(uint32_t width, uint32_t height, uint16_t format, uint16_t layout) {
    if (!width || !height || width > 16384 || height > 16384 || width % 16 || height % 4 ||
        layout != NM_LAYOUT_LINEAR || (format != NM_FMT_RGBA8_UNORM && format != NM_FMT_BGRA8_UNORM)) return false;
    const auto wide = (width + NM_ADRENO830_TILE_ALIGN_W - 1) / NM_ADRENO830_TILE_ALIGN_W;
    const auto tall = (height + NM_ADRENO830_TILE_ALIGN_H - 1) / NM_ADRENO830_TILE_ALIGN_H;
    const auto bytes = uint64_t(wide) * NM_ADRENO830_TILE_ALIGN_W * tall * NM_ADRENO830_TILE_ALIGN_H * 4;
    return bytes <= nm::pm4_a830::compute_a830_gmem_cache_config(true).usable_gmem_bytes;
}

namespace adreno830 {
namespace {
using Builder = nm::pm4_a830::A830IbBuilder;
using Resources = std::span<const NmResourceDescriptor>;
using Attachment = NmRenderPassAttachmentDesc;
constexpr auto invalid = NM_EMIT_ERR_INVALID_ARGUMENT;
constexpr auto unsupported = NM_EMIT_ERR_UNSUPPORTED_FEATURE;
constexpr auto bounds = NM_EMIT_ERR_BOUNDS_OVERFLOW;
constexpr auto alignment = NM_EMIT_ERR_INVALID_ALIGNMENT;
constexpr uint32_t unused = 0xfc;
#define EMIT(expr) do { const auto status = (expr); if (status != NM_EMIT_OK) return status; } while (0)
#define REG(...) EMIT(ib.emit_reg32(__VA_ARGS__))
#define ADDR(...) EMIT(ib.emit_reg64(__VA_ARGS__))

uint32_t low(uint64_t v) { return static_cast<uint32_t>(v); }
uint32_t high(uint64_t v) { return low(v >> 32); }
float fp(uint32_t v) { return std::bit_cast<float>(v); }
uint32_t alignTo(uint32_t n, uint32_t a) { return ((n + a - 1) / a) * a; }

template<class T> T read(const uint8_t *p) {
    T result;
    std::memcpy(&result, p, sizeof result);
    return result;
}

// metal-plan uses relocations, not contiguous resource spans, for operations
// that reference several BOs. Only single-resource commands supply a subspan.
const NmResourceDescriptor *find(Resources table, uint64_t va, uint64_t size) {
    if (!va || !size || va >= (1ull << 48) || size > (1ull << 48) - va) return nullptr;
    for (const auto &res : table) {
        const auto &a = res.gpu_addr;
        if (a.va <= va && a.size_bytes >= size && va - a.va <= a.size_bytes - size) return &res;
    }
    return nullptr;
}

struct Format {
    a6xx_format hw;
    uint32_t bytes;
    a6xx_2d_ifmt ifmt;
    a3xx_color_swap swap = WZYX;
    a6xx_sp_a2d_output_ifmt_type type = OUTPUT_IFMT_2D_FLOAT;
    bool srgb = false;
    bool snorm = false;
};

Format colorFormat(uint16_t fmt) {
    switch (fmt) {
    case NM_FMT_A8_UNORM: return {FMT6_A8_UNORM, 1, R2D_UNORM8};
    case NM_FMT_R8_UNORM: return {FMT6_8_UNORM, 1, R2D_UNORM8};
    case NM_FMT_RG8_UNORM: return {FMT6_8_8_UNORM, 2, R2D_UNORM8};
    case NM_FMT_RGBA8_UNORM: return {FMT6_8_8_8_8_UNORM, 4, R2D_UNORM8};
    case NM_FMT_BGRA8_UNORM: return {FMT6_8_8_8_8_UNORM, 4, R2D_UNORM8, WXYZ};
    case NM_FMT_RGBA8_UNORM_SRGB: case NM_FMT_BGRA8_UNORM_SRGB:
        return {FMT6_8_8_8_8_UNORM, 4, R2D_UNORM8_SRGB,
                fmt == NM_FMT_BGRA8_UNORM_SRGB ? WXYZ : WZYX, OUTPUT_IFMT_2D_FLOAT, true};
    case NM_FMT_R8_SNORM: return {FMT6_8_SNORM, 1, R2D_UNORM8, WZYX, OUTPUT_IFMT_2D_FLOAT, false, true};
    case NM_FMT_RG8_SNORM: return {FMT6_8_8_SNORM, 2, R2D_UNORM8, WZYX, OUTPUT_IFMT_2D_FLOAT, false, true};
    case NM_FMT_RGBA8_SNORM: return {FMT6_8_8_8_8_SNORM, 4, R2D_UNORM8, WZYX, OUTPUT_IFMT_2D_FLOAT, false, true};
    case NM_FMT_RGB10A2_UNORM: return {FMT6_10_10_10_2_UNORM_DEST, 4, R2D_FLOAT16};
    case NM_FMT_BGR10A2_UNORM: return {FMT6_10_10_10_2_UNORM_DEST, 4, R2D_FLOAT16, WXYZ};
    case NM_FMT_RG11B10_FLOAT: return {FMT6_11_11_10_FLOAT, 4, R2D_FLOAT16};
    case NM_FMT_R16_UNORM: return {FMT6_16_UNORM, 2, R2D_FLOAT32};
    case NM_FMT_RG16_UNORM: return {FMT6_16_16_UNORM, 4, R2D_FLOAT32};
    case NM_FMT_RGBA16_UNORM: return {FMT6_16_16_16_16_UNORM, 8, R2D_FLOAT32};
    case NM_FMT_R16_FLOAT: return {FMT6_16_FLOAT, 2, R2D_FLOAT16};
    case NM_FMT_RG16_FLOAT: return {FMT6_16_16_FLOAT, 4, R2D_FLOAT16};
    case NM_FMT_RGBA16_FLOAT: return {FMT6_16_16_16_16_FLOAT, 8, R2D_FLOAT16};
    case NM_FMT_R32_FLOAT: return {FMT6_32_FLOAT, 4, R2D_FLOAT32};
    case NM_FMT_RG32_FLOAT: return {FMT6_32_32_FLOAT, 8, R2D_FLOAT32};
    case NM_FMT_RGBA32_FLOAT: return {FMT6_32_32_32_32_FLOAT, 16, R2D_FLOAT32};
#define INTEGER(name, hw, bytes, bits) \
    case NM_FMT_##name##_SINT: return {FMT6_##hw##_SINT, bytes, R2D_INT##bits, WZYX, OUTPUT_IFMT_2D_SINT}; \
    case NM_FMT_##name##_UINT: return {FMT6_##hw##_UINT, bytes, R2D_INT##bits, WZYX, OUTPUT_IFMT_2D_UINT}
    INTEGER(R8, 8, 1, 8);
    INTEGER(RG8, 8_8, 2, 8);
    INTEGER(RGBA8, 8_8_8_8, 4, 8);
    INTEGER(R16, 16, 2, 16);
    INTEGER(RG16, 16_16, 4, 16);
    INTEGER(RGBA16, 16_16_16_16, 8, 16);
    INTEGER(R32, 32, 4, 32);
    INTEGER(RG32, 32_32, 8, 32);
    INTEGER(RGBA32, 32_32_32_32, 16, 32);
#undef INTEGER
    default: return {FMT6_NONE, 0, R2D_UNORM8};
    }
}

// RB_A2D consumes four intermediate lanes, unlike the packed GMEM clear.
uint32_t halfRTZ(uint32_t v) {
    const uint32_t sign = (v >> 16) & 0x8000, e = (v >> 23) & 255, m = v & 0x7fffff;
    if (e == 255) return sign | (m ? 0x7e00 : 0x7c00);
    if (e > 142) return sign | 0x7bff;
    if (e < 103) return sign;
    if (e < 113) return sign | ((m | 0x800000) >> (126 - e));
    return sign | ((e - 112) << 10) | (m >> 13);
}

uint32_t clearLane(Format f, uint32_t value, unsigned lane) {
    if (f.type != OUTPUT_IFMT_2D_FLOAT) return value;
    if (f.ifmt == R2D_FLOAT16) return halfRTZ(value);
    const float c = fp(value);
    const float x = std::fmin(1.0f, std::fmax(0.0f, c));
    if (f.snorm) return static_cast<uint32_t>(std::lround(std::fmin(1.0f, std::fmax(-1.0f, c)) * 127)) & 255;
    if (f.ifmt == R2D_FLOAT32) {
        if (f.hw == FMT6_16_UNORM || f.hw == FMT6_16_16_UNORM || f.hw == FMT6_16_16_16_16_UNORM)
            return fui(std::round(x * 65535) / 65535);
        return value;
    }
    const float u = f.srgb && lane < 3 ? (x <= 0.0031308f ? x * 12.92f : 1.055f * std::pow(x, 1.0f / 2.4f) - 0.055f) : x;
    return static_cast<uint32_t>(std::lround(u * 255));
}

struct Surface {
    uint64_t va, flags = 0;
    uint32_t pitch, layer = 0, flagPitch = 0, flagLayer = 0;
    a6xx_tile_mode tile = TILE6_LINEAR;
};

NmEmitStatus clear(Builder &ib, const DrawState &s, Surface dst, Format f, const uint32_t values[4]) {
    const bool packed10 = f.hw == FMT6_10_10_10_2_UNORM_DEST;
    EMIT(ib.emit_set_marker(RM6_BLIT2DSCALE));
    REG(A6XX_RB_A2D_PIXEL_CNTL(.pixel_op = PIXEL_OP_DISABLED));
    REG(A6XX_RB_A2D_BLT_CNTL(.solid_color = true, .color_format = f.hw, .mask = 15u, .ifmt = f.ifmt));
    REG(GRAS_A2D_BLT_CNTL(A8XX, .solid_color = true, .color_format = f.hw, .mask = 15u, .ifmt = f.ifmt));
    REG(TPL1_A2D_BLT_CNTL(A8XX, .raw_copy = false, .type = A6XX_TEX_2D));
    REG(SP_A2D_OUTPUT_INFO(A8XX, .half_precision = f.ifmt == R2D_FLOAT16 && !packed10,
        .ifmt_type = f.type, .color_format = packed10 ? FMT6_16_16_16_16_FLOAT : f.hw, .srgb = f.srgb, .mask = 15u));
    REG(A6XX_RB_A2D_DEST_BUFFER_INFO(.color_format = f.hw, .tile_mode = dst.tile,
        .color_swap = dst.tile == TILE6_LINEAR ? f.swap : WZYX, .flags = dst.flags != 0, .srgb = f.srgb));
    ADDR(pack_A6XX_RB_A2D_DEST_BUFFER_BASE({.qword = dst.va}));
    REG(A6XX_RB_A2D_DEST_BUFFER_PITCH(.rb_a2d_dest_buffer_pitch = dst.pitch));
    if (dst.flags) {
        ADDR(pack_A6XX_RB_A2D_DEST_FLAG_BUFFER_BASE({.qword = dst.flags}));
        REG(A6XX_RB_A2D_DEST_FLAG_BUFFER_PITCH(.pitch = dst.flagPitch, .array_pitch = dst.flagLayer));
    }
    uint32_t lanes[4];
    for (unsigned i = 0; i < 4; ++i) lanes[i] = clearLane(f, values[i], i);
    EMIT(ib.emit_pkt4(REG_A6XX_RB_A2D_CLEAR_COLOR_DW0, lanes, 4));
    REG(GRAS_A2D_DEST_TL(A8XX, .x = 0u, .y = 0u));
    REG(GRAS_A2D_DEST_BR(A8XX, .x = s.width - 1, .y = s.height - 1));
    const uint32_t op = CP_BLIT_0_OP(BLIT_OP_SCALE);
    return ib.emit_pkt7(CP_BLIT, &op, 1);
}

NmEmitStatus surface(Resources resources, const DrawState &s, const Attachment &a, Surface &dst, bool gmem = false) {
    if (a.width < s.width || a.width > 16384 || a.height < s.height || a.height > 16384 ||
        a.load_action > NM_LOAD_ACTION_CLEAR || !a.stride_bytes || a.stride_bytes > 0x3fffc0) return invalid;
    if (a.store_action > NM_STORE_ACTION_STORE || a.sample_count != 1) return unsupported;
    if ((a.va | a.stride_bytes) & 63) return alignment;
    // Core Animation reuses the same heap address for different views in one
    // batch. Dimensions, access and tile approval must belong to one view.
    if (!a.va || !a.size_bytes || a.va >= (1ull << 48) || a.size_bytes > (1ull << 48) - a.va) return bounds;
    const uint32_t required = gmem ? NM_VIS_GMEM_APPROVED_BY_BACKEND :
        a.layout == NM_LAYOUT_UBWC_4 ? NM_VIS_UBWC_APPROVED_BY_BACKEND : 0;
    NmEmitStatus match = bounds;
    for (const auto &r : resources) {
        if (r.gpu_addr.va != a.va || r.gpu_addr.size_bytes < a.size_bytes || !(r.visibility.gpu_access_mask & 2) ||
            r.pixel_format != a.pixel_format || r.layout != a.layout || r.stride_bytes != a.stride_bytes ||
            r.width != a.width || r.height != a.height) continue;
        match = (r.visibility.capability_flags & required) == required ? NM_EMIT_OK : unsupported;
        if (match == NM_EMIT_OK) break;
    }
    if (match != NM_EMIT_OK) return match;
    dst.va = a.va;
    dst.pitch = a.stride_bytes;
    const auto fmt = colorFormat(a.pixel_format);
    if (a.layout == NM_LAYOUT_UBWC_4) {
        if (a.va & 4095) return alignment;
        NmA830Ubwc5Layout l{};
        EMIT(nm_a830_compute_ubwc5_layout(a.width, a.height, a.pixel_format, 1, 1, 1, &l));
        if (l.pixel_pitch != dst.pitch || l.total_bo_bytes > a.size_bytes || uint64_t(dst.pitch) * a.height != a.array_pitch_bytes) return bounds;
        dst.flags = a.va;
        dst.va += l.pixel_offset;
        dst.flagPitch = l.flag_pitch;
        dst.flagLayer = l.flag_layer_size >> 2;
        dst.layer = l.pixel_layer_size;
        dst.tile = TILE6_3;
    } else if (a.layout == NM_LAYOUT_TILED_6_3) {
        if (a.va & 4095) return alignment;
        dst.tile = TILE6_3;
        if (!fmt.bytes) {
            NmA830Tiled63Layout l{};
            EMIT(nm_a830_compute_tiled63_layout(a.width, a.height, a.pixel_format, 1, 1, &l));
            if (l.pixel_pitch != a.stride_bytes || l.total_bo_bytes > a.size_bytes || l.layer_size != a.array_pitch_bytes) return bounds;
            dst.layer = l.layer_size;
        } else {
            const bool small = fmt.bytes == 1 || a.pixel_format == NM_FMT_RG8_UNORM || a.pixel_format == NM_FMT_RG8_SNORM ||
                               a.pixel_format == NM_FMT_RG8_SINT || a.pixel_format == NM_FMT_RG8_UINT;
            const uint32_t pitchAlign = small ? 128 : std::max(256u, fmt.bytes * 64);
            const uint64_t size = uint64_t(dst.pitch) * alignTo(a.height, small ? 32 : 16);
            if (dst.pitch < fmt.bytes * a.width || dst.pitch % pitchAlign || size > UINT32_MAX - 4095 ||
                alignTo(low(size), 4096) != a.array_pitch_bytes || a.array_pitch_bytes > a.size_bytes) return bounds;
            dst.layer = a.array_pitch_bytes;
        }
    } else if ((a.layout == NM_LAYOUT_LINEAR || a.layout == NM_LAYOUT_SCANOUT_LINEAR) && fmt.bytes) {
        const uint64_t extent = uint64_t(a.height) * dst.pitch;
        if (dst.pitch < fmt.bytes * a.width || extent > a.size_bytes || extent != a.array_pitch_bytes) return bounds;
        dst.layer = a.array_pitch_bytes;
    } else return unsupported;
    return NM_EMIT_OK;
}

NmEmitStatus viewport(DrawState &s, Builder &ib, const NmViewportScissorPayload &p) {
    if (p.viewport_index >= s.viewports.size() || !std::isfinite(p.znear) || !std::isfinite(p.zfar) ||
        !(p.width > 0 && p.width <= 32768 && p.height > 0 && p.height <= 32768) ||
        !(std::abs(p.origin_x) <= 32768 && std::abs(p.origin_y) <= 32768) ||
        p.znear < 0 || p.znear > 1 || p.zfar < 0 || p.zfar > 1 || p.flags ||
        !p.scissor_w || !p.scissor_h ||
        uint64_t(p.scissor_x) + p.scissor_w > 16384 || uint64_t(p.scissor_y) + p.scissor_h > 16384 ||
        p.guardband_horz > 511 || p.guardband_vert > 511) return invalid;

    // PSOs select a viewport but don't write these registers. A zeroed
    // transform can't match a valid width, including at the start of a pass.
    const int idx = static_cast<int>(p.viewport_index);
    auto &last = s.viewports[idx];
    const std::array transform{fui(p.origin_x), fui(p.origin_y), fui(p.width), fui(p.height), fui(p.znear), fui(p.zfar)};
    const auto tl = GRAS_SC_SCREEN_SCISSOR_TL(A8XX, idx, .x = p.scissor_x, .y = p.scissor_y);
    const auto br = GRAS_SC_SCREEN_SCISSOR_BR(A8XX, idx, .x = p.scissor_x + p.scissor_w - 1, .y = p.scissor_y + p.scissor_h - 1);
    const std::array scissor{low(tl.value), low(br.value)};
    if (last.transform == transform) {
        if (last.scissor == scissor) return NM_EMIT_OK;
        // Turnip tu6_emit_scissor: TL and inclusive BR are adjacent on A8XX.
        EMIT(ib.emit_pkt4(tl.reg, scissor.data(), scissor.size()));
    } else {
        EMIT(ib.emit_viewport_scissor(p.viewport_index, p.origin_x, p.origin_y, p.width, p.height,
            p.znear, p.zfar, p.scissor_x, p.scissor_y, p.scissor_w, p.scissor_h));
        const auto minCoord = [](float x) { return static_cast<uint32_t>(std::clamp(x, 0.f, 16383.f)); };
        const auto maxCoord = [](float x) { return static_cast<uint32_t>(std::clamp(std::ceil(x), 1.f, 16384.f)) - 1; };
        REG(GRAS_SC_VIEWPORT_SCISSOR_TL(A8XX, idx, .x = minCoord(p.origin_x), .y = minCoord(p.origin_y)));
        REG(GRAS_SC_VIEWPORT_SCISSOR_BR(A8XX, idx, .x = maxCoord(p.origin_x + p.width), .y = maxCoord(p.origin_y + p.height)));
        last.transform = transform;
    }
    last.scissor = scissor;
    return NM_EMIT_OK;
}

NmEmitStatus guardband(DrawState &s, Builder &ib, uint32_t h, uint32_t v) {
    const auto reg = GRAS_CL_GUARDBAND_CLIP_ADJ(A8XX, .horz = h, .vert = v);
    if (s.guardband != reg.value) {
        REG(reg);
        s.guardband = low(reg.value);
    }
    return NM_EMIT_OK;
}

bool stencil(uint32_t format) { return format == NM_FMT_STENCIL8 || format == NM_FMT_DEPTH32_FLOAT_STENCIL8; }

NmEmitStatus depthTarget(Builder &ib, DrawState &s, const Attachment &a, Resources table, bool &cleared) {
    Surface z{}, st{};
    if (s.depthFormat) {
        if (s.depthFormat != NM_FMT_DEPTH16_UNORM && s.depthFormat != NM_FMT_DEPTH32_FLOAT && !stencil(s.depthFormat)) return unsupported;
        EMIT(surface(table, s, a, z));
        if (a.flags & ~31u || (a.flags && !stencil(s.depthFormat))) return unsupported;
        if (s.depthFormat == NM_FMT_STENCIL8) st = z;
        if (s.depthFormat == NM_FMT_DEPTH32_FLOAT_STENCIL8) {
            NmA830Tiled63Layout l{};
            EMIT(nm_a830_compute_tiled63_layout(a.width, a.height, NM_FMT_STENCIL8, 1, 1, &l));
            z.layer -= l.layer_size;
            st = {.va = z.va + z.layer, .pitch = l.pixel_pitch, .layer = l.layer_size, .tile = TILE6_3};
        }
        if (a.load_action == NM_LOAD_ACTION_CLEAR && s.depthFormat != NM_FMT_STENCIL8) {
            const bool d16 = s.depthFormat == NM_FMT_DEPTH16_UNORM;
            const uint32_t value[4] = {fui(std::clamp(fp(a.clear_value[0]), 0.f, 1.f)), 0, 0, 0};
            EMIT(clear(ib, s, z, {d16 ? FMT6_16_UNORM : FMT6_32_FLOAT, d16 ? 2u : 4u, R2D_FLOAT32}, value));
            cleared = true;
        }
    }
    const auto fmt = !s.depthFormat ? DEPTH6_NONE : s.depthFormat == NM_FMT_DEPTH16_UNORM ? DEPTH6_16 : DEPTH6_32;
    REG(RB_DEPTH_BUFFER_INFO(A8XX, .depth_format = fmt, .tilemode = z.tile, .losslesscompen = z.flags != 0));
    REG(GRAS_SU_DEPTH_BUFFER_INFO(A8XX, .depth_format = fmt));
    REG(A6XX_RB_DEPTH_BUFFER_PITCH(.rb_depth_buffer_pitch = z.pitch));
    REG(A6XX_RB_DEPTH_BUFFER_ARRAY_PITCH(.rb_depth_buffer_array_pitch = z.layer));
    ADDR(pack_A6XX_RB_DEPTH_BUFFER_BASE({.qword = z.va}));
    ADDR(pack_A6XX_RB_DEPTH_FLAG_BUFFER_BASE({.qword = z.flags}));
    REG(A6XX_RB_DEPTH_FLAG_BUFFER_PITCH(.pitch = z.flagPitch, .array_pitch = z.flagLayer));
    REG(RB_STENCIL_BUFFER_INFO(A8XX, .separate_stencil = st.va != 0, .tilemode = st.tile));
    if (st.va) {
        REG(A6XX_RB_STENCIL_BUFFER_PITCH(.rb_stencil_buffer_pitch = st.pitch));
        REG(A6XX_RB_STENCIL_BUFFER_ARRAY_PITCH(.rb_stencil_buffer_array_pitch = st.layer));
        ADDR(pack_A6XX_RB_STENCIL_BUFFER_BASE({.qword = st.va}));
    }
    return NM_EMIT_OK;
}

NmEmitStatus event(Builder &ib, vgt_event_type type) {
    const uint32_t word = low(CP_EVENT_WRITE7_0(.event = type, .write_src = EV_WRITE_USER_32B, .write_dst = EV_DST_RAM).value);
    return ib.emit_pkt7(CP_EVENT_WRITE7, &word, 1);
}

// One physical tile, one uncompressed color attachment. No visibility stream
// or replay required. The store must be emitted *after* the last draw.
NmEmitStatus tileTransfer(Builder &ib, const Attachment &a, bool store) {
    const auto f = colorFormat(a.pixel_format);
    if (store) EMIT(ib.emit_set_marker(RM6_BIN_RESOLVE, true));
    REG(A6XX_RB_RESOLVE_SYSTEM_BUFFER_INFO(.tile_mode = TILE6_LINEAR, .samples = MSAA_ONE,
        .color_swap = f.swap, .color_format = f.hw));
    ADDR(pack_A6XX_RB_RESOLVE_SYSTEM_BUFFER_BASE({.qword = a.va}));
    REG(A6XX_RB_RESOLVE_SYSTEM_BUFFER_PITCH(.rb_resolve_system_buffer_pitch = a.stride_bytes));
    REG(A6XX_RB_RESOLVE_GMEM_BUFFER_BASE(.dword = 0u));
    REG(A6XX_RB_RESOLVE_GMEM_BUFFER_INFO(.samples = MSAA_ONE));
    REG(A6XX_RB_RESOLVE_CNTL_0(.dword = 0u));
    const bool clearing = !store && a.load_action == NM_LOAD_ACTION_CLEAR;
    if (clearing) {
        uint32_t packed[4]{};
        for (unsigned i = 0; i < 4; ++i) packed[0] |= clearLane(f, a.clear_value[i], i) << (8 * i);
        EMIT(ib.emit_pkt4(REG_A6XX_RB_RESOLVE_CLEAR_COLOR_DW0, packed, 4));
    }
    REG(A6XX_RB_RESOLVE_OPERATION(.type = store ? BLIT_EVENT_STORE : clearing ? BLIT_EVENT_CLEAR : BLIT_EVENT_LOAD,
        .clear_mask = clearing ? 15u : 0u));
    EMIT(event(ib, CCU_RESOLVE));
    return event(ib, CCU_END_RESOLVE_GROUP);
}

NmEmitStatus begin(DrawState &s, Builder &ib, const NmRenderPassBeginPayload &p, Resources table, bool feedback) {
    if (!p.render_width || p.render_width > 16384 || !p.render_height || p.render_height > 16384 ||
        p.color_count > 8 || p.has_depth_stencil > 1 || (!p.color_count && !p.has_depth_stencil)) return invalid;
    if (p.sample_count != 1 || p.reserved > 1 || p.render_mode > NM_RENDER_MODE_GMEM) return unsupported;
    s.width = p.render_width;
    s.height = p.render_height;
    s.colors = p.color_count;
    s.depthFormat = p.has_depth_stencil ? p.depth_stencil.pixel_format : 0;
    if (p.has_depth_stencil && !s.depthFormat) return invalid;
    const bool gmem = p.render_mode == NM_RENDER_MODE_GMEM;
    if (feedback && gmem) return unsupported;
    const uint32_t w = gmem ? alignTo(s.width, NM_ADRENO830_TILE_ALIGN_W) : 0;
    const uint32_t h = gmem ? alignTo(s.height, NM_ADRENO830_TILE_ALIGN_H) : 0;
    if (gmem) {
        const auto &a = p.colors[0];
        if (s.colors != 1 || s.depthFormat ||
            !nm_a830_single_tile(s.width, s.height, a.pixel_format, a.layout))
            return unsupported;
        s.tile = a;
    }
    EMIT(ib.emit_barrier(true, true, true));
    EMIT(ib.emit_ccu_and_vpc_config(gmem));
    bool cleared = false;
    uint32_t srgb = 0, active = 0;
    for (unsigned i = 0; i < 8; ++i) {
        const auto &a = p.colors[i];
        if (i >= s.colors || !a.pixel_format) {
            if (i < s.colors && (a.va || a.flags || a.load_action || a.store_action)) return invalid;
            REG(RB_MRT_BUF_INFO(A8XX, i, .dword = 0u));
            REG(A6XX_SP_PS_MRT_REG(i, .dword = 0u));
            continue;
        }
        const auto f = colorFormat(a.pixel_format);
        if (!f.bytes || a.flags) return unsupported;
        Surface rt{};
        EMIT(surface(table, s, a, rt, gmem));
        if (!gmem && a.load_action == NM_LOAD_ACTION_CLEAR) {
            EMIT(clear(ib, s, rt, f, a.clear_value));
            cleared = true;
        }
        s.formats[i] = a.pixel_format;
        active |= 1u << i;
        if (f.srgb) srgb |= 1u << i;
        REG(RB_MRT_BUF_INFO(A8XX, i, .color_format = f.hw, .color_tile_mode = gmem ? TILE6_2 : rt.tile,
            .color_swap = gmem || rt.tile != TILE6_LINEAR ? WZYX : f.swap, .losslesscompen = rt.flags != 0));
        REG(A6XX_RB_MRT_PITCH(i, .rb_mrt_pitch = rt.pitch));
        REG(A6XX_RB_MRT_ARRAY_PITCH(i, .rb_mrt_array_pitch = rt.layer));
        ADDR(pack_A6XX_RB_MRT_BASE(i, {.qword = rt.va}));
        REG(A6XX_RB_MRT_BASE_GMEM(i, .dword = 0u));
        ADDR(pack_A6XX_RB_COLOR_FLAG_BUFFER_ADDR(i, {.qword = rt.flags}));
        REG(A6XX_RB_COLOR_FLAG_BUFFER_PITCH(i, .pitch = rt.flagPitch, .array_pitch = rt.flagLayer));
        REG(A6XX_SP_PS_MRT_REG(i, .color_format = f.hw, .color_sint = f.type == OUTPUT_IFMT_2D_SINT,
            .color_uint = f.type == OUTPUT_IFMT_2D_UINT));
    }
    if (!active && !s.depthFormat) return invalid;
    EMIT(depthTarget(ib, s, p.depth_stencil, table, cleared));
    if (stencil(s.depthFormat)) {
        const auto &a = p.depth_stencil;
        const bool separate = (a.flags & NM_ATT_FLAG_HAS_STENCIL_ACTIONS) != 0;
        const uint32_t load = separate ? a.flags & 3u : a.load_action;
        if (load > NM_LOAD_ACTION_CLEAR || (separate && ((a.flags >> 2) & 3) > NM_STORE_ACTION_STORE)) return unsupported;
        if (load == NM_LOAD_ACTION_CLEAR) {
            NmA830Tiled63Layout l{};
            EMIT(nm_a830_compute_tiled63_layout(a.width, a.height, NM_FMT_STENCIL8, 1, 1, &l));
            Surface st{.va = a.va + a.array_pitch_bytes - l.layer_size, .pitch = l.pixel_pitch, .tile = TILE6_3};
            const uint32_t value[4] = {p.stencil_clear_value & 255, 0, 0, 0};
            EMIT(clear(ib, s, st, {FMT6_8_UINT, 1, R2D_INT8, WZYX, OUTPUT_IFMT_2D_UINT}, value));
            cleared = true;
        }
    }
    // Without a 2D clear only register writes followed the entry barrier.
    // Keep the resolve transition for GMEM and drain every actual clear.
    if (gmem || cleared) {
        EMIT(event(ib, CCU_RESOLVE_CLEAN));
        EMIT(ib.emit_barrier(true, true, true));
    }
    EMIT(ib.emit_set_marker(gmem ? RM6_BIN_RENDER_START : RM6_DIRECT_RENDER, gmem));
    const uint32_t zero = 0, one = 1;
    EMIT(ib.emit_pkt7(CP_SKIP_IB2_ENABLE_GLOBAL, &zero, 1));
    EMIT(ib.emit_pkt7(CP_SET_VISIBILITY_OVERRIDE, &one, 1));
    EMIT(ib.emit_pkt7(CP_SET_MODE, &zero, 1));
    REG(A6XX_VFD_RENDER_MODE(.render_mode = RENDERING_PASS));
    // NativeMetal f90e39359e and Turnip tu6_emit_prim_order: overlapping
    // fragments reading an attachment need raster order. Gen8 moved this
    // register and removed CCUSINGLECACHELINESIZE; use the A8XX packer.
    REG(GRAS_SC_CNTL(A8XX, .single_prim_mode = feedback ? FLUSH_PER_OVERLAP_AND_OVERWRITE : NO_FLUSH));
    REG(GRAS_BIN_FOVEAT(A8XX, .dword = 0u));
    REG(RB_BIN_FOVEAT(A8XX, .dword = 0u));
    EMIT(ib.emit_bin_geometry(w, h, gmem, active, s.depthFormat != 0, stencil(s.depthFormat)));
    // The resolve engine has its own bin stride, separate from MRT dimensions.
    REG(RB_RESOLVE_CNTL_3(A8XX, .binw = w, .binh = h));
    REG(RB_BUFFER_CNTL(A8XX, .z_sysmem = !gmem, .s_sysmem = !gmem, .rt0_sysmem = !gmem,
        .rt1_sysmem = !gmem, .rt2_sysmem = !gmem, .rt3_sysmem = !gmem, .rt4_sysmem = !gmem,
        .rt5_sysmem = !gmem, .rt6_sysmem = !gmem, .rt7_sysmem = !gmem));
    REG(RB_CLEAR_TARGET(A8XX, .clear_mode = gmem ? CLEAR_MODE_GMEM : CLEAR_MODE_SYSMEM));
    REG(A6XX_RB_WINDOW_OFFSET(.dword = 0u));
    REG(SP_WINDOW_OFFSET(A8XX, .dword = 0u));
    REG(A6XX_TPL1_WINDOW_OFFSET(.dword = 0u));
    REG(A6XX_RB_RESOLVE_WINDOW_OFFSET(.dword = 0u));
    REG(GRAS_SC_WINDOW_SCISSOR_TL(A8XX, .dword = 0u));
    REG(GRAS_SC_WINDOW_SCISSOR_BR(A8XX, .x = s.width - 1, .y = s.height - 1));
    if (gmem) {
        REG(RB_RESOLVE_GMEM_DIMENSION(A8XX, .width = w, .height = h));
        REG(RB_RESOLVE_GMEM_PARTITION(A8XX, .dword = 0u));
        REG(RB_RESOLVE_GMEM_BUFFER_CNTL(A8XX, .full_in_gmem = false));
        REG(A6XX_RB_RESOLVE_CNTL_1(.dword = 0u));
        REG(A6XX_RB_RESOLVE_CNTL_2(.x = s.width - 1, .y = s.height - 1));
        if (s.tile.load_action != NM_LOAD_ACTION_DONT_CARE) EMIT(tileTransfer(ib, s.tile, false));
    }
    REG(A6XX_RB_SRGB_CNTL(.dword = srgb));
    REG(A6XX_SP_SRGB_CNTL(.dword = srgb));
    REG(GRAS_SC_RAS_MSAA_CNTL(A8XX, .samples = MSAA_ONE));
    REG(GRAS_SC_DEST_MSAA_CNTL(A8XX, .samples = MSAA_ONE, .msaa_disable = true));
    REG(A6XX_RB_RAS_MSAA_CNTL(.samples = MSAA_ONE));
    REG(A6XX_RB_DEST_MSAA_CNTL(.samples = MSAA_ONE, .msaa_disable = true));
    REG(A6XX_TPL1_RAS_MSAA_CNTL(.samples = MSAA_ONE));
    REG(A6XX_TPL1_DEST_MSAA_CNTL(.samples = MSAA_ONE, .msaa_disable = true));
    REG(GRAS_SC_MSAA_SAMPLE_POS_CNTL(A8XX, .location_enable = false));
    REG(A6XX_RB_MSAA_SAMPLE_POS_CNTL(.location_enable = false));
    REG(GRAS_LRZ_CNTL(A8XX, .enable = false));
    REG(A6XX_RB_LRZ_CNTL(.enable = false));
    REG(A6XX_RB_DEPTH_CNTL(.o_depth_01_clamp_en = true));
    REG(A6XX_RB_STENCIL_CNTL(.stencil_enable = false));
    REG(GRAS_SU_DEPTH_CNTL(A8XX, .z_test_enable = false));
    REG(GRAS_SU_STENCIL_CNTL(A8XX, .stencil_enable = false));
    const uint32_t black[4]{};
    EMIT(ib.emit_pkt4(REG_A6XX_RB_BLEND_CONSTANT_RED_FP32, black, 4));
    EMIT(viewport(s, ib, {.width = float(s.width), .height = float(s.height), .zfar = 1,
                          .scissor_w = s.width, .scissor_h = s.height}));
    return guardband(s, ib, 446, 446);
}

NmEmitStatus raster(Builder &ib, const DrawState &s) {
    REG(GRAS_SU_CNTL(A8XX, .cull_front = s.cull == NM_CULL_FRONT, .cull_back = s.cull == NM_CULL_BACK,
        .front_cw = s.frontCW, .linehalfwidth = 0.5f, .poly_offset = s.offset, .line_mode = RECTANGULAR));
    REG(GRAS_CL_CNTL(A8XX, .znear_clip_disable = s.clamp, .zfar_clip_disable = s.clamp,
        .z_clamp_enable = true, .zero_gb_scale_z = true, .vp_clip_code_ignore = true));
    return NM_EMIT_OK;
}

// VFD and VPC register banks survive SP_UPDATE_CNTL, which clears queued
// CP_LOAD_STATE6 loads (a6xx.xml). Only compare initialized, active words.
template<size_t N>
NmEmitStatus inputBank(Builder &ib, uint32_t reg, uint32_t (&last)[N], const uint32_t (&words)[N],
                       bool known, uint32_t count = N) {
    if (!count || (known && std::equal(words, words + count, last))) return NM_EMIT_OK;
    EMIT(ib.emit_pkt4(reg, words, count));
    std::copy_n(words, count, last);
    return NM_EMIT_OK;
}

NmEmitStatus inputCounts(Builder &ib, DrawState &s, uint32_t attrs, uint32_t sideband) {
    if (!s.pipeline || s.attributes != attrs)
        REG(A6XX_VFD_CNTL_0(.fetch_cnt = attrs, .decode_cnt = attrs));
    if (!s.pipeline || s.attributes != attrs || s.sideband != sideband)
        REG(PC_VS_INPUT_CNTL(A8XX, .instr_cnt = attrs, .sideband_cnt = sideband));
    s.attributes = attrs;
    s.sideband = sideband;
    return NM_EMIT_OK;
}

NmEmitStatus blend(Builder &ib, const DrawState &s, const NmRenderPipelineMrtExtPayload &m, uint32_t flags, bool dual) {
    constexpr adreno_rb_blend_factor factors[] = {
        FACTOR_ZERO, FACTOR_ONE, FACTOR_SRC_COLOR, FACTOR_ONE_MINUS_SRC_COLOR,
        FACTOR_SRC_ALPHA, FACTOR_ONE_MINUS_SRC_ALPHA, FACTOR_DST_COLOR, FACTOR_ONE_MINUS_DST_COLOR,
        FACTOR_DST_ALPHA, FACTOR_ONE_MINUS_DST_ALPHA, FACTOR_SRC_ALPHA_SATURATE, FACTOR_CONSTANT_COLOR,
        FACTOR_ONE_MINUS_CONSTANT_COLOR, FACTOR_CONSTANT_ALPHA, FACTOR_ONE_MINUS_CONSTANT_ALPHA,
        FACTOR_SRC1_COLOR, FACTOR_ONE_MINUS_SRC1_COLOR, FACTOR_SRC1_ALPHA, FACTOR_ONE_MINUS_SRC1_ALPHA};
    constexpr a3xx_rb_blend_opcode ops[] = {BLEND_DST_PLUS_SRC, BLEND_SRC_MINUS_DST, BLEND_DST_MINUS_SRC,
                                            BLEND_MIN_DST_SRC, BLEND_MAX_DST_SRC};
    if (m.mrt_count != s.colors || m.flags || (dual && (s.colors != 1 || m.mrts[1].ps_output_regid >= unused))) return unsupported;
    uint32_t blendMask = 0, outMask = 0;
    // The first bind resets all unused slots. Attachments are fixed until
    // END_PASS, but slot 1 can switch between dual-source and disabled.
    const unsigned slots = s.pipeline ? std::max(2u, s.colors) : 8u;
    for (unsigned i = 0; i < slots; ++i) {
        const auto &r = m.mrts[i];
        if (i < s.colors && r.pixel_format != s.formats[i]) return invalid;
        const bool active = s.formats[i] != 0;
        const bool output = active || (i == 1 && dual);
        const bool enabled = active && r.blend_enable;
        if (output && (r.ps_output_regid > unused || r.ps_output_half > 1 || r.color_write_mask > 15 || r.blend_enable > 1)) return invalid;
        const uint32_t mask = active ? r.color_write_mask : 0;
        if (enabled) {
            if (colorFormat(s.formats[i]).type != OUTPUT_IFMT_2D_FLOAT) return unsupported;
            const auto last = dual ? NM_BLEND_ONE_MINUS_SRC1_ALPHA : NM_BLEND_ONE_MINUS_BLEND_ALPHA;
            if (std::max({r.src_rgb_factor, r.dst_rgb_factor, r.src_alpha_factor, r.dst_alpha_factor}) > last ||
                r.rgb_blend_op > NM_BLEND_OP_MAX || r.alpha_blend_op > NM_BLEND_OP_MAX) return invalid;
            blendMask |= 1u << i;
            REG(A6XX_RB_MRT_BLEND_CONTROL(i, .rgb_src_factor = factors[r.src_rgb_factor],
                .rgb_blend_opcode = ops[r.rgb_blend_op], .rgb_dest_factor = factors[r.dst_rgb_factor],
                .alpha_src_factor = factors[r.src_alpha_factor], .alpha_blend_opcode = ops[r.alpha_blend_op],
                .alpha_dest_factor = factors[r.dst_alpha_factor]));
        }
        REG(A6XX_RB_MRT_CONTROL(i, .color_blend_en = enabled, .alpha_blend_en = enabled,
            .rop_code = ROP_COPY, .component_enable = mask));
        REG(SP_MRT_BLEND_CNTL_REG(A8XX, i, .color_blend_en = enabled, .alpha_blend_en = enabled,
            .component_write_mask = mask));
        REG(A6XX_SP_PS_OUTPUT_REG(i, .regid = output ? r.ps_output_regid : unused,
            .half_precision = output && r.ps_output_half));
        if (output && r.ps_output_regid != unused) outMask |= 15u << (4 * i);
    }
    const bool coverage = flags & NM_EXT2_FLAG_ALPHA_TO_COVERAGE;
    const bool one = flags & NM_EXT2_FLAG_ALPHA_TO_ONE;
    const uint32_t count = coverage ? std::max(1u, s.colors) : s.colors;
    REG(A6XX_SP_PS_MRT_CNTL(.mrt = count));
    REG(A6XX_RB_PS_MRT_CNTL(.mrt = count));
    REG(A6XX_SP_PS_OUTPUT_MASK(.dword = outMask));
    REG(A6XX_RB_PS_OUTPUT_MASK(.dword = outMask));
    REG(SP_BLEND_CNTL(A8XX, .enable_blend = blendMask, .independent_blend_en = true,
        .dual_color_in_enable = dual, .alpha_to_coverage = coverage, .alpha_to_one = one));
    REG(A6XX_RB_BLEND_CNTL(.blend_reads_dest = blendMask, .independent_blend = true,
        .dual_color_in_enable = dual, .alpha_to_coverage = coverage, .alpha_to_one = one, .sample_mask = 0xffffu));
    return NM_EMIT_OK;
}

NmEmitStatus prefetch(Builder &ib, const NmFsPrefetchPayload &pf) {
    if (pf.count > 4 || pf.ij_write_disable > 1 || pf.end_of_quad > 1) return invalid;
    REG(A6XX_SP_PS_INITIAL_TEX_LOAD_CNTL(.count = pf.count, .ij_write_disable = pf.ij_write_disable != 0,
        .endofquad = pf.end_of_quad != 0, .constslotid = 511u, .constslotid4coord = 511u));
    for (unsigned i = 0; i < pf.count; ++i) {
        const auto &c = pf.cmds[i];
        if (c.src > 127 || c.dst > 63 || c.samp_id > 7 || c.tex_id > 7 || c.wrmask > 15 ||
            c.cmd < TEX_PREFETCH_SAM || c.cmd > TEX_PREFETCH_GATHER4A || c.half_precision > 1 || c.bindless > 1) return invalid;
        if (!c.bindless) return unsupported;
        REG(SP_PS_INITIAL_TEX_LOAD_CMD(A8XX, i, .src = c.src, .samp_id = c.samp_id, .tex_id = c.tex_id,
            .dst = c.dst, .wrmask = c.wrmask, .half = c.half_precision != 0, .bindless = true,
            .cmd = static_cast<a6xx_tex_prefetch_cmd>(c.cmd)));
        REG(A6XX_SP_PS_INITIAL_TEX_INDEX_CMD(i, .samp_id = c.samp_bindless_id, .tex_id = c.tex_bindless_id));
    }
    return NM_EMIT_OK;
}

NmEmitStatus fragment(Builder &ib, const NmRenderPipelinePayload &p, const NmRenderPipelineLinkageExtPayload &l,
                      const NmRenderPipelineMrtExtPayload &m, const DrawState &s) {
    const auto *ij = l.fs_ij_regid;
    const auto face = l.fs_face_regid, sample = l.fs_sample_id_regid, mask = l.fs_sample_mask_in_regid;
    const auto xy = l.fs_coord_xy_regid, zw = l.fs_coord_zw_regid, coord = l.fs_fragcoord_compmask;
    const bool sampleRate = l.flags & NM_LINK_FLAG_SAMPLE_SHADING;
    const bool fragFace = face != unused || (l.flags & NM_LINK_FLAG_FRAG_FACE);
    const bool varying = p.num_nonpos_var != 0;
    const bool center = ij[3] != unused;
    const bool dual = l.flags & NM_LINK_FLAG_DUAL_SRC_BLEND;
    const bool z = m.fs_depth_regid != unused, sm = m.fs_smask_regid != unused, st = l.fs_stencilref_regid != unused;
    if (std::max({face, sample, mask, xy, zw, m.fs_depth_regid, m.fs_smask_regid, l.fs_stencilref_regid}) > unused || coord > 15) return invalid;
    uint32_t regs = (face != unused) + (sample != unused) + (mask != unused) + 2 * ((xy != unused) + (zw != unused));
    for (unsigned i = 0; i < 7; ++i) {
        if (ij[i] > unused) return invalid;
        if (ij[i] != unused) regs += i == 3 ? 1 : 2;
    }
    REG(SP_LB_PARAM_LIMIT(A8XX, .primallocthreshold = 7u));
    REG(RB_LB_PARAM_LIMIT(A8XX, .primallocthreshold = 7u));
    REG(SP_REG_PROG_ID_0(A8XX, .faceregid = face, .sampleid = sample, .samplemask = mask, .centerrhw = ij[3]));
    REG(SP_REG_PROG_ID_1(A8XX, .ij_persp_pixel = ij[0], .ij_linear_pixel = ij[4],
        .ij_persp_centroid = ij[2], .ij_linear_centroid = ij[5]));
    REG(SP_REG_PROG_ID_2(A8XX, .ij_persp_sample = ij[1], .ij_linear_sample = ij[6],
        .xycoordregid = xy, .zwcoordregid = zw));
    REG(SP_REG_PROG_ID_3(A8XX, .linelengthregid = unused, .foveationqualityregid = unused));
    REG(SP_PS_CNTL_1(A8XX, .sysval_regs_count = regs, .defer_wave_alloc_dis = true, .evict_buf_mode = 1u));
    REG(SP_PS_WAVE_CNTL(A8XX, .threadsize = THREAD64, .varyings = varying));
    const bool lp = ij[4] != unused || (center && !sampleRate), ls = ij[6] != unused || (center && sampleRate);
    REG(GRAS_CL_INTERP_CNTL(A8XX, .ij_persp_pixel = ij[0] != unused, .ij_persp_centroid = ij[2] != unused,
        .ij_persp_sample = ij[1] != unused, .ij_linear_pixel = lp, .ij_linear_centroid = ij[5] != unused,
        .ij_linear_sample = ls, .coord_mask = coord, .faceness = fragFace, .centerrhw = center));
    REG(A6XX_RB_INTERP_CNTL(.ij_persp_pixel = ij[0] != unused, .ij_persp_centroid = ij[2] != unused,
        .ij_persp_sample = ij[1] != unused, .ij_linear_pixel = lp, .ij_linear_centroid = ij[5] != unused,
        .ij_linear_sample = ls, .coord_mask = coord, .interp_en = varying));
    const auto sampleMode = sampleRate ? FRAGCOORD_SAMPLE : FRAGCOORD_CENTER;
    REG(A6XX_RB_PS_INPUT_CNTL(.samplemask = mask != unused, .postdepthcoverage = (l.flags & NM_LINK_FLAG_POST_DEPTH_COVERAGE) != 0,
        .faceness = fragFace, .sampleid = sample != unused, .fragcoordsamplemode = sampleMode, .centerrhw = center));
    REG(A6XX_RB_PS_SAMPLEFREQ_CNTL(.per_samp_mode = sampleRate));
    REG(GRAS_LRZ_PS_INPUT_CNTL(A8XX, .sampleid = sample != unused, .fragcoordsamplemode = sampleMode));
    REG(A6XX_GRAS_LRZ_PS_SAMPLEFREQ_CNTL(.per_samp_mode = sampleRate));
    REG(A6XX_SP_PS_OUTPUT_CNTL(.dual_color_in_enable = dual, .depth_regid = m.fs_depth_regid,
        .sampmask_regid = m.fs_smask_regid, .stencilref_regid = l.fs_stencilref_regid));
    REG(A6XX_RB_PS_OUTPUT_CNTL(.dual_color_in_enable = dual, .frag_writes_z = z, .frag_writes_sampmask = sm,
        .frag_writes_stencilref = st));
    REG(SP_PS_OUTPUT_CONST_CNTL(A8XX, .enabled = false));
    REG(SP_PS_OUTPUT_CONST_MASK(A8XX, .dword = 0u));
    const auto zmode = z || sm || st || (l.flags & NM_LINK_FLAG_FORCE_LATE_Z) || s.depthFormat == NM_FMT_STENCIL8 ? A6XX_LATE_Z : A6XX_EARLY_Z;
    REG(A6XX_RB_DEPTH_PLANE_CNTL(.z_mode = zmode));
    REG(GRAS_SU_DEPTH_PLANE_CNTL(A8XX, .z_mode = zmode));
    return prefetch(ib, {.ij_write_disable = ij[0] == unused, .end_of_quad = (l.flags & NM_LINK_FLAG_PREFETCH_END_OF_QUAD) != 0});
}

NmEmitStatus linkage(Builder &ib, DrawState &s, const NmRenderPipelinePayload &p,
                     const NmRenderPipelineLinkageExtPayload &l, const NmRenderPipelineExt2Payload &x) {
    const bool pointSize = p.psize_loc != 255;
    const bool prim = l.primid_loc != 255;
    if (!p.vs_out_count || p.vs_out_count > 32 || p.vpc_stride > 255 || p.vpc_stride < 4 ||
        p.num_nonpos_var > 128 || p.num_nonpos_var > p.vpc_stride || p.pos_loc > p.vpc_stride - 4 ||
        (pointSize && p.psize_loc >= p.vpc_stride) || ((x.ext2_flags & NM_EXT2_FLAG_HAS_PSIZE) && !pointSize) ||
        l.sp_out_reg_count != (p.vs_out_count + 1) / 2 || l.sp_vpc_dst_count != (p.vs_out_count + 3) / 4 ||
        x.clip_mask > 255 || x.clip_dist_03_loc > 255 || x.clip_dist_47_loc > 255 ||
        l.primid_loc > 255 || l.viewport_loc > 255) return invalid;
    if (l.layer_loc != 255 || l.viewid_loc != 255) return unsupported;
    for (unsigned i = 0; i < p.vs_out_count; ++i) {
        const unsigned out = (l.vs_out_reg[i / 2] >> ((i % 2) * 16)) & 0xffff;
        const unsigned loc = (l.vs_vpc_dst[i / 4] >> ((i % 4) * 8)) & 255;
        if ((out & 0xf000) || !(out & 0xf00) || (out & 255) >= unused || loc >= p.vpc_stride) return invalid;
    }
    EMIT(ib.emit_pkt4(REG_A6XX_SP_VS_OUTPUT_REG(0), l.vs_out_reg, l.sp_out_reg_count));
    EMIT(ib.emit_pkt4(REG_A6XX_SP_VS_VPC_DEST_REG(0), l.vs_vpc_dst, l.sp_vpc_dst_count));
    REG(A6XX_SP_VS_OUTPUT_CNTL(.out = p.vs_out_count));
    REG(VPC_VS_CNTL(A8XX, .stride_in_vpc = p.vpc_stride, .positionloc = p.pos_loc, .psizeloc = p.psize_loc));
    REG(VPC_VS_CLIP_CULL_CNTL(A8XX, .clip_mask = x.clip_mask, .clip_dist_03_loc = x.clip_dist_03_loc,
        .clip_dist_47_loc = x.clip_dist_47_loc));
    REG(GRAS_CL_VS_CLIP_CULL_DISTANCE(A8XX, .clip_mask = x.clip_mask));
    REG(VPC_VS_SIV_CNTL(A8XX, .layerloc = 255u, .viewloc = l.viewport_loc, .shadingrateloc = 255u));
    REG(GRAS_SU_VS_SIV_CNTL(A8XX, .writes_view = l.viewport_loc != 255));
    REG(PC_VS_CNTL(A8XX, .stride_in_vpc = p.vpc_stride, .psize = pointSize, .view = l.viewport_loc != 255,
        .primitive_id = prim, .clip_mask = x.clip_mask));
    REG(VPC_PS_CNTL(A8XX, .numnonposvar = p.num_nonpos_var, .primidloc = l.primid_loc,
        .varying = p.num_nonpos_var != 0, .viewidloc = 255u));
    uint32_t disable[4];
    for (unsigned i = 0; i < 4; ++i) {
        const unsigned count = std::clamp(p.num_nonpos_var, i * 32, (i + 1) * 32) - i * 32;
        const uint32_t mask = l.flags & NM_LINK_FLAG_HAS_VARMASK ? l.varmask[i] : low((1ull << count) - 1);
        disable[i] = ~mask;
    }
    EMIT(inputBank(ib, VPC_VARYING_LM_TRANSFER_CNTL_DISABLE(A8XX, 0).reg, s.varyingDisable, disable, s.pipeline));
    EMIT(inputBank(ib, VPC_VARYING_INTERP_MODE_MODE(A8XX, 0).reg, s.interp, l.vpc_interp_mode, s.pipeline));
    EMIT(inputBank(ib, VPC_VARYING_REPLACE_MODE_MODE(A8XX, 0).reg, s.replace, l.vpc_ps_repl_mode, s.pipeline));
    REG(A6XX_VFD_CNTL_1(.regid4vtx = p.vfd_vertex_regid, .regid4inst = p.vfd_instance_regid,
        .regid4primid = unused, .regid4viewid = unused));
    // No tessellation, geometry shader, multiview or stream-out in this
    // pass. Primitive ID and the VS system-value registers still vary by PSO.
    if (!s.pipeline) {
        REG(A6XX_VFD_CNTL_2(.regid_hsrelpatchid = unused, .regid_invocationid = unused));
        REG(A6XX_VFD_CNTL_3(.regid_dsprimid = unused, .regid_dsrelpatchid = unused, .regid_tessx = unused, .regid_tessy = unused));
        REG(A6XX_VFD_CNTL_4(.regid_dsviewid = unused));
        REG(A6XX_VFD_CNTL_5(.regid_gsheader = unused, .regid_gsviewid = unused));
        REG(A6XX_VFD_STEREO_RENDERING_CNTL(.disablemultipos = true, .views = 1u));
        REG(VPC_STEREO_RENDERING_CNTL(A8XX, .disablemultipos = true, .views = 1u));
        REG(PC_STEREO_RENDERING_CNTL(A8XX, .disablemultipos = true, .views = 1u));
        REG(GRAS_SU_STEREO_CNTL(A8XX, .rendertargetindexincr = false, .viewportindexincr = false));
        REG(VPC_SO_OVERRIDE(A8XX, .disable = true));
        REG(GRAS_SU_POINT_MINMAX(A8XX, .min = 0.0625f, .max = 4092.0f));
        REG(GRAS_SU_POINT_SIZE(A8XX, .gras_su_point_size = 1.0f));
    }
    REG(A6XX_VFD_CNTL_6(.primid4psen = prim));
    REG(VPC_RAST_STREAM_CNTL(A8XX, .discard = (x.ext2_flags & NM_EXT2_FLAG_RASTER_DISCARD) != 0));
    const auto mode = p.fill_mode == 1 ? POLYMODE6_LINES : POLYMODE6_TRIANGLES;
    REG(VPC_RAST_CNTL(A8XX, .mode = mode));
    REG(VPC_PS_RAST_CNTL(A8XX, .mode = mode));
    REG(PC_DGEN_RAST_CNTL(A8XX, .mode = mode));
    REG(GRAS_RAST_CNTL(A8XX, .mode = mode));
    return NM_EMIT_OK;
}

bool scratch(Resources table, uint64_t va, uint32_t item, uint32_t perSp, bool wave) {
    if (!va) return !item && !perSp;
    return !(va & 4095) && std::has_single_bit(item) && item >= 512 && item <= 65536 &&
           perSp == item * 4096 * (wave ? 2u : 1u) && find(table, va, uint64_t(perSp) * NM_ADRENO830_NUM_CCU);
}

NmEmitStatus pipeline(DrawState &s, Builder &ib, const uint8_t *data, uint32_t size, Resources table) {
    constexpr uint32_t base = sizeof(NmRenderPipelinePayload), mrt = base + sizeof(NmRenderPipelineMrtExtPayload);
    constexpr uint32_t link = mrt + sizeof(NmRenderPipelineLinkageExtPayload), ext = link + sizeof(NmRenderPipelineExt2Payload);
    if (size != base && size != mrt && size != link && size != ext) return invalid;
    const auto p = read<NmRenderPipelinePayload>(data);
    if ((p.vs_va | p.fs_va) & 127) return alignment;
    const auto *vs = find(table, p.vs_va, uint64_t(p.vs_instrlen) * 128);
    const auto *fs = find(table, p.fs_va, uint64_t(p.fs_instrlen) * 128);
    if (!vs || !fs || vs->token.kind != NM_RES_SHADER_BINARY || fs->token.kind != NM_RES_SHADER_BINARY) return bounds;
    if (p.sample_count != 1 || p.fill_mode > 1 || (p.fs_flags & ~5u) || (p.vs_flags & ~1u)) return unsupported;
    if (p.vs_constlen_vec4s > 512 || p.fs_constlen_vec4s > 512 || p.vs_full_regs > 63 || p.fs_full_regs > 63 ||
        p.vs_half_regs > 63 || p.fs_half_regs > 63 || p.vs_branchstack > 127 || p.fs_branchstack > 127 ||
        p.cull_mode > NM_CULL_BACK || p.front_facing_cw > 1 || p.vfd_vertex_regid > unused || p.vfd_instance_regid > unused) return invalid;
    NmRenderPipelineMrtExtPayload m{};
    if (size >= mrt) m = read<NmRenderPipelineMrtExtPayload>(data + base);
    else {
        if (p.mrt0_format > UINT16_MAX || p.ps_output_regid > unused || p.color_write_mask > 15 || p.blend_enable > 1 ||
            std::max({p.src_rgb_factor, p.src_alpha_factor, p.dst_rgb_factor, p.dst_alpha_factor, p.rgb_blend_op, p.alpha_blend_op}) > 255) return invalid;
        m.mrt_count = p.mrt0_format != NM_FMT_NONE;
        m.fs_depth_regid = m.fs_smask_regid = unused;
        m.mrts[0] = {uint16_t(p.mrt0_format), uint8_t(p.color_write_mask), uint8_t(p.blend_enable),
            uint8_t(p.src_rgb_factor), uint8_t(p.dst_rgb_factor), uint8_t(p.rgb_blend_op), uint8_t(p.src_alpha_factor),
            uint8_t(p.dst_alpha_factor), uint8_t(p.alpha_blend_op), uint8_t(p.ps_output_regid), uint8_t((p.fs_flags >> 2) & 1), 0};
    }
    NmRenderPipelineLinkageExtPayload l{};
    if (size >= link) l = read<NmRenderPipelineLinkageExtPayload>(data + mrt);
    // The Rust builder inserts an empty linkage extension for ext2-only callers.
    if (!l.sp_out_reg_count && !l.sp_vpc_dst_count && !l.flags) {
        if (p.vs_out_count > 8) return unsupported;
        l.sp_out_reg_count = (p.vs_out_count + 1) / 2;
        l.sp_vpc_dst_count = (p.vs_out_count + 3) / 4;
        std::memcpy(l.vs_out_reg, p.vs_out_reg, sizeof p.vs_out_reg);
        std::memcpy(l.vs_vpc_dst, p.vs_vpc_dst, sizeof p.vs_vpc_dst);
        l.layer_loc = l.viewport_loc = l.primid_loc = l.viewid_loc = 255;
        l.fs_face_regid = l.fs_sample_id_regid = l.fs_sample_mask_in_regid = unused;
        l.fs_coord_xy_regid = l.fs_coord_zw_regid = l.fs_stencilref_regid = unused;
        std::fill_n(l.fs_ij_regid, 7, unused);
        l.fs_ij_regid[0] = p.ps_ij_persp_pixel_regid;
    }
    NmRenderPipelineExt2Payload x{};
    x.clip_dist_03_loc = x.clip_dist_47_loc = 255;
    if (size == ext) x = read<NmRenderPipelineExt2Payload>(data + link);
    if ((x.ext2_flags & ~63u) || (l.flags & ~511u) || x.vs_driver_param_dwords > 4) return unsupported;
    const bool vw = x.ext2_flags & NM_EXT2_FLAG_VS_PVT_PER_WAVE, fw = x.ext2_flags & NM_EXT2_FLAG_FS_PVT_PER_WAVE;
    if (!scratch(table, x.vs_pvtmem_va, x.vs_pvtmem_size_per_item, x.vs_pvtmem_total_size, vw) ||
        !scratch(table, x.fs_pvtmem_va, x.fs_pvtmem_size_per_item, x.fs_pvtmem_total_size, fw)) return bounds;
    s.vsConstants = std::max(8u, alignTo(p.vs_constlen_vec4s, 4));
    s.fsConstants = std::max(4u, alignTo(p.fs_constlen_vec4s, 4));
    if (s.vsConstants + s.fsConstants > 512) return bounds;
    s.driverWords = x.vs_driver_param_dwords;
    s.driverOffset = s.driverWords ? x.vs_driver_param_offset_vec4 : 0;
    if (s.driverOffset >= s.vsConstants) return bounds;
    const uint32_t sideband = (p.vfd_vertex_regid != unused) + (p.vfd_instance_regid != unused);
    if (!s.dynamicCull) { s.cull = p.cull_mode; s.frontCW = p.front_facing_cw != 0; }
    REG(A6XX_SP_MODE_CNTL(.constant_demotion_enable = true, .isammode = ISAMMODE_GL));
    REG(SP_UPDATE_CNTL(A8XX, .vs_state = true, .hs_state = true, .ds_state = true, .gs_state = true,
        .fs_state = true, .gfx_uav = true));
    s.driverParamsKnown = false;
    REG(SP_VS_CONST_CONFIG(A8XX, .constlen = s.vsConstants, .enabled = true));
    REG(SP_HS_CONST_CONFIG(A8XX, .enabled = false));
    REG(SP_DS_CONST_CONFIG(A8XX, .enabled = false));
    REG(SP_GS_CONST_CONFIG(A8XX, .enabled = false));
    REG(SP_PS_CONST_CONFIG(A8XX, .constlen = s.fsConstants, .enabled = true));
    REG(A6XX_SP_VS_CONFIG(.bindless_tex = true, .bindless_samp = true, .bindless_uav = true, .bindless_ubo = true, .enabled = true));
    REG(A6XX_SP_HS_CONFIG(.enabled = false));
    REG(A6XX_SP_DS_CONFIG(.enabled = false));
    REG(A6XX_SP_GS_CONFIG(.enabled = false));
    REG(A6XX_SP_PS_CONFIG(.bindless_tex = true, .bindless_samp = true, .bindless_uav = true, .bindless_ubo = true, .enabled = true));
    REG(A6XX_SP_VS_CNTL_0(.halfregfootprint = p.vs_half_regs, .fullregfootprint = p.vs_full_regs,
        .branchstack = p.vs_branchstack, .mergedregs = true, .earlypreamble = (p.vs_flags & 1) != 0));
    REG(A6XX_SP_VS_INSTR_SIZE(.sp_vs_instr_size = p.vs_instrlen));
    REG(A6XX_SP_VS_PROGRAM_COUNTER_OFFSET(.dword = 0u));
    ADDR(pack_A6XX_SP_VS_BASE({.qword = p.vs_va}));
    REG(A6XX_SP_VS_PVT_MEM_PARAM(.memsizeperitem = x.vs_pvtmem_size_per_item));
    ADDR(pack_A6XX_SP_VS_PVT_MEM_BASE({.qword = x.vs_pvtmem_va}));
    REG(A6XX_SP_VS_PVT_MEM_SIZE(.totalpvtmemsize = x.vs_pvtmem_total_size, .perwavememlayout = vw));
    REG(A6XX_SP_VS_PVT_MEM_STACK_OFFSET(.offset = x.vs_pvtmem_total_size));
    REG(SP_VS_VGS_CNTL(A8XX, .dword = 0u));
    ADDR(pack_A6XX_SP_HS_BASE({.qword = 0}));
    ADDR(pack_A6XX_SP_DS_BASE({.qword = 0}));
    ADDR(pack_A6XX_SP_GS_BASE({.qword = 0}));
    const bool quad = l.flags & NM_LINK_FLAG_NEED_FULL_QUAD, lod = l.flags & NM_LINK_FLAG_NEED_PIXLOD;
    REG(A6XX_SP_PS_CNTL_0(.halfregfootprint = p.fs_half_regs, .fullregfootprint = p.fs_full_regs,
        .branchstack = p.fs_branchstack, .threadsize = THREAD64, .varying = p.num_nonpos_var != 0,
        .lodpixmask = quad, .inoutregoverlap = true, .pixlodenable = lod, .earlypreamble = (p.fs_flags & 1) != 0,
        .mergedregs = true));
    REG(RB_PS_CNTL(A8XX, .pixlodenable = lod, .lodpixmask = quad));
    REG(A6XX_SP_PS_INSTR_SIZE(.sp_ps_instr_size = p.fs_instrlen));
    REG(A6XX_SP_PS_PROGRAM_COUNTER_OFFSET(.dword = 0u));
    ADDR(pack_A6XX_SP_PS_BASE({.qword = p.fs_va}));
    REG(A6XX_SP_PS_PVT_MEM_PARAM(.memsizeperitem = x.fs_pvtmem_size_per_item));
    ADDR(pack_A6XX_SP_PS_PVT_MEM_BASE({.qword = x.fs_pvtmem_va}));
    REG(A6XX_SP_PS_PVT_MEM_SIZE(.totalpvtmemsize = x.fs_pvtmem_total_size, .perwavememlayout = fw));
    REG(A6XX_SP_PS_PVT_MEM_STACK_OFFSET(.offset = x.fs_pvtmem_total_size));
    REG(SP_PS_VGS_CNTL(A8XX, .dword = 0u));
    EMIT(inputCounts(ib, s, s.attributes, sideband));
    EMIT(linkage(ib, s, p, l, x));
    EMIT(fragment(ib, p, l, m, s));
    EMIT(blend(ib, s, m, x.ext2_flags, l.flags & NM_LINK_FLAG_DUAL_SRC_BLEND));
    EMIT(raster(ib, s));
    s.pipeline = true;
    return NM_EMIT_OK;
}

struct Attribute {
    a6xx_format hw;
    uint8_t components, bytes;
    bool integer = false;
};

// Wire order is frozen by NmVertexFormat. The 3-component entries are real
// VFD formats; do not round to four or read past tightly packed buffers.
constexpr Attribute attributes[] = {
    {FMT6_NONE, 0, 0}, {FMT6_32_FLOAT, 1, 4}, {FMT6_32_32_FLOAT, 2, 8},
    {FMT6_32_32_32_FLOAT, 3, 12}, {FMT6_32_32_32_32_FLOAT, 4, 16}, {FMT6_8_8_8_8_UNORM, 4, 4},
    {FMT6_16_16_FLOAT, 2, 4}, {FMT6_16_16_16_16_FLOAT, 4, 8}, {FMT6_32_UINT, 1, 4, true}, {FMT6_32_32_32_32_UINT, 4, 16, true},
#define ATTRS(bits, n, b) {FMT6_##bits##_UINT, n, b, true}, {FMT6_##bits##_UNORM, n, b}
    ATTRS(8, 1, 1), ATTRS(8_8, 2, 2), ATTRS(8_8_8, 3, 3), {FMT6_8_8_8_8_UINT, 4, 4, true},
#define SIGNED_ATTRS(bits, n, b) {FMT6_##bits##_SINT, n, b, true}, {FMT6_##bits##_SNORM, n, b}
    SIGNED_ATTRS(8, 1, 1), SIGNED_ATTRS(8_8, 2, 2), SIGNED_ATTRS(8_8_8, 3, 3), SIGNED_ATTRS(8_8_8_8, 4, 4),
    ATTRS(16, 1, 2), ATTRS(16_16, 2, 4), ATTRS(16_16_16, 3, 6), ATTRS(16_16_16_16, 4, 8),
    SIGNED_ATTRS(16, 1, 2), SIGNED_ATTRS(16_16, 2, 4), SIGNED_ATTRS(16_16_16, 3, 6), SIGNED_ATTRS(16_16_16_16, 4, 8),
#undef ATTRS
#undef SIGNED_ATTRS
    {FMT6_16_FLOAT, 1, 2}, {FMT6_16_16_16_FLOAT, 3, 6}, {FMT6_32_SINT, 1, 4, true},
    {FMT6_32_32_SINT, 2, 8, true}, {FMT6_32_32_32_SINT, 3, 12, true}, {FMT6_32_32_32_32_SINT, 4, 16, true},
    {FMT6_32_32_UINT, 2, 8, true}, {FMT6_32_32_32_UINT, 3, 12, true}, {FMT6_8_8_8_8_UNORM, 4, 4},
    {FMT6_10_10_10_2_UNORM, 4, 4}, {FMT6_10_10_10_2_SNORM, 4, 4}
};
static_assert(std::size(attributes) == NM_VTX_FMT_INT1010102_NORM + 1);

NmEmitStatus vertices(DrawState &s, Builder &ib, const NmVertexInputPayload &v, Resources table) {
    if (v.attr_count > 8 || v.binding_count > 8) return invalid;
    for (unsigned i = 0; i < v.binding_count; ++i) {
        const auto &b = v.bindings[i];
        if (b.step_function > 1 || b.size_bytes > UINT32_MAX || !find(table, b.va, b.size_bytes)) return bounds;
        const uint32_t words[] = {low(b.va), high(b.va), low(b.size_bytes), b.stride};
        EMIT(inputBank(ib, REG_A6XX_VFD_VERTEX_BUFFER_BASE(i), s.vertexBuffers[i], words, s.vertexBuffers[i][2] != 0));
    }
    // Turnip tu6_emit_vertex_input / tu6_emit_vfd_dest: fetch and step
    // form a pair per attribute, destinations occupy a separate bank.
    uint32_t fetch[16], dest[8];
    for (unsigned i = 0; i < v.attr_count; ++i) {
        const auto &a = v.attrs[i];
        if (!a.vertex_format || a.vertex_format >= std::size(attributes) || a.buffer_index >= v.binding_count || a.offset > 4095) return invalid;
        const auto &b = v.bindings[a.buffer_index];
        const auto &f = attributes[a.vertex_format];
        // The A830 frontend packs the reflected write mask above the 8-bit
        // register. Unreflected attributes use the source format's width.
        const uint32_t reg = a.dst_regid & 255, requested = a.dst_regid >> 8;
        const uint32_t mask = requested ? requested : (1u << f.components) - 1;
        if (mask > 15 || reg + std::bit_width(mask) > unused || a.offset + f.bytes > b.size_bytes) return bounds;
        fetch[2 * i] = low(A6XX_VFD_FETCH_INSTR_INSTR(i, .idx = a.buffer_index, .offset = a.offset,
            .instanced = b.step_function != 0, .format = f.hw,
            .swap = a.vertex_format == NM_VTX_FMT_UCHAR4_NORM_BGRA ? WXYZ : WZYX, .unk30 = true, ._float = !f.integer).value);
        fetch[2 * i + 1] = 1;
        dest[i] = low(A6XX_VFD_DEST_CNTL_INSTR(i, .writemask = mask, .regid = reg).value);
    }
    const bool known = v.attr_count <= s.attributes;
    EMIT(inputBank(ib, REG_A6XX_VFD_FETCH_INSTR_INSTR(0), s.fetch, fetch, known, 2 * v.attr_count));
    EMIT(inputBank(ib, REG_A6XX_VFD_DEST_CNTL_INSTR(0), s.dest, dest, known, v.attr_count));
    return inputCounts(ib, s, v.attr_count, s.sideband);
}

NmEmitStatus depth(const DrawState &s, Builder &ib, const NmDepthStencilPayload &d) {
    if (d.depth_test_enable > 1 || d.depth_write_enable > 1 || d.depth_compare_func > 7 || d.stencil_enable > 1) return invalid;
    const bool z = d.depth_test_enable || d.depth_write_enable, st = d.stencil_enable;
    if ((z && (!s.depthFormat || s.depthFormat == NM_FMT_STENCIL8)) || (st && !stencil(s.depthFormat))) return unsupported;
    const auto func = d.depth_test_enable ? static_cast<adreno_compare_func>(d.depth_compare_func) : FUNC_ALWAYS;
    REG(A6XX_RB_DEPTH_CNTL(.z_test_enable = z, .z_write_enable = d.depth_write_enable != 0, .zfunc = func,
        .z_clamp_enable = true, .z_read_enable = z && func != FUNC_NEVER && func != FUNC_ALWAYS, .o_depth_01_clamp_en = true));
    REG(GRAS_SU_DEPTH_CNTL(A8XX, .z_test_enable = z));
    const auto face = [](uint32_t word) { return (word & (1u << 16)) ? word : uint32_t(FUNC_ALWAYS); };
    const auto op = [](uint32_t word, unsigned shift) { return static_cast<adreno_stencil_op>((word >> shift) & 7); };
    const uint32_t f = face(d.stencil_front_word), b = face(d.stencil_back_word), masks = d.stencil_read_write_mask;
    REG(A6XX_RB_STENCIL_CNTL(.stencil_enable = st, .stencil_enable_bf = st, .stencil_read = st,
        .func = static_cast<adreno_compare_func>(f & 7), .fail = op(f, 4), .zpass = op(f, 8), .zfail = op(f, 12),
        .func_bf = static_cast<adreno_compare_func>(b & 7), .fail_bf = op(b, 4), .zpass_bf = op(b, 8), .zfail_bf = op(b, 12)));
    REG(GRAS_SU_STENCIL_CNTL(A8XX, .stencil_enable = st));
    REG(A6XX_RB_STENCIL_REF_CNTL(.ref = d.stencil_ref & 255, .bfref = (d.stencil_ref >> 8) & 255));
    REG(A6XX_RB_STENCIL_MASK(.mask = masks & 255, .bfmask = (masks >> 8) & 255));
    REG(A6XX_RB_STENCIL_WRITE_MASK(.wrmask = (masks >> 16) & 255, .bfwrmask = masks >> 24));
    return NM_EMIT_OK;
}

NmEmitStatus constants(Builder &ib, a6xx_state_block block, uint32_t offset, const uint8_t *bytes, uint32_t size) {
    // Keep the transient packet small; CP_LOAD_STATE6 addresses whole vec4s.
    const auto op = block == SB6_VS_SHADER ? CP_LOAD_STATE6_GEOM : CP_LOAD_STATE6_FRAG;
    while (size) {
        const uint32_t n = std::min(256u, size), units = (n + 15) / 16;
        uint32_t words[3 + 64];
        words[0] = low(CP_LOAD_STATE6_0(.dst_off = offset, .state_type = ST6_CONSTANTS, .state_src = SS6_DIRECT,
            .state_block = block, .num_unit = units).value);
        words[1] = words[2] = 0;
        std::memcpy(words + 3, bytes, n);
        if (n & 15) std::memset(reinterpret_cast<uint8_t *>(words + 3) + n, 0, 16 - (n & 15));
        EMIT(ib.emit_pkt7(op, words, 3 + 4 * units));
        size -= n;
        bytes += n;
        offset += units;
    }
    return NM_EMIT_OK;
}

NmEmitStatus shaderData(DrawState &s, Builder &ib, const NmCommandRecord &c, const uint8_t *data, Resources refs) {
    const auto *a = c.inline_args;
    if (!s.pipeline || (a[0] != 0 && a[0] != 4)) return invalid;
    const auto block = a[0] ? SB6_FS_SHADER : SB6_VS_SHADER;
    if (c.opcode == NM_CMD_SET_GRAPHICS_CONSTANTS) {
        const uint32_t limit = a[0] ? s.fsConstants : s.vsConstants;
        if (!c.payload_bytes || a[1] >= limit || c.payload_bytes > (limit - a[1]) * 16) return bounds;
        // Even one byte in the driver vec4 replaces all four lanes.
        if (block == SB6_VS_SHADER && a[1] <= s.driverOffset && (s.driverOffset - a[1]) * 16 < c.payload_bytes)
            s.driverParamsKnown = false;
        return constants(ib, block, low(a[1]), data, c.payload_bytes);
    }
    if (c.payload_bytes || a[1] >= 16 || !a[3] || a[3] > 0x7fffu * 16 || refs.size() != 1 ||
        !find(refs, a[2], (a[3] + 15) & ~15ull)) return bounds;
    if (a[2] & 15) return alignment;
    const uint32_t words[] = {
        low(CP_LOAD_STATE6_0(.dst_off = low(a[1]), .state_type = ST6_UBO, .state_src = SS6_DIRECT,
            .state_block = block, .num_unit = 1u).value), 0, 0, A6XX_UBO_0_BASE_LO(low(a[2])),
        A6XX_UBO_1_BASE_HI(high(a[2])) | A6XX_UBO_1_SIZE(low((a[3] + 15) / 16))};
    return ib.emit_pkt7(a[0] ? CP_LOAD_STATE6_FRAG : CP_LOAD_STATE6_GEOM, words, 5);
}

NmEmitStatus geometry(Builder &ib, DrawState &s, const NmCommandRecord &c,
                      const uint8_t *data, Resources table, Resources refs) {
    constexpr pc_di_primtype prims[] = {DI_PT_POINTLIST, DI_PT_LINELIST, DI_PT_LINESTRIP, DI_PT_TRILIST, DI_PT_TRISTRIP};
    const auto *a = c.inline_args;
    const bool indexed = c.opcode == NM_CMD_DRAW_INDEXED_PRIMITIVES || c.opcode == NM_CMD_DRAW_INDEXED_PRIMITIVES_INDIRECT;
    const bool indirect = c.opcode == NM_CMD_DRAW_PRIMITIVES_INDIRECT || c.opcode == NM_CMD_DRAW_INDEXED_PRIMITIVES_INDIRECT;
    const uint64_t info = a[unsigned(indexed) + unsigned(indirect)];
    if (!s.pipeline || low(info) >= std::size(prims) || (indexed && high(info) > NM_INDEX_TYPE_UINT32) ||
        (!indexed && !indirect && high(info)) || (c.payload_bytes && (!indexed || c.payload_bytes != 8))) return invalid;
    const auto prim = prims[low(info)];
    const bool wide = indexed && high(info);
    const auto indexSize = wide ? INDEX4_SIZE_32_BIT : INDEX4_SIZE_16_BIT;
    const uint32_t maxIndices = low(indirect ? a[3] : a[2]);
    if (indexed) {
        const uint64_t bytes = uint64_t(maxIndices) * (wide ? 4 : 2);
        if (a[0] & (wide ? 3u : 1u)) return alignment;
        if ((!indirect && (a[4] != bytes || refs.size() != 1)) || !find(indirect ? table : refs, a[0], bytes)) return bounds;
    }
    const uint32_t flags = c.payload_bytes ? read<uint32_t>(data) : 0;
    if (flags & ~3u) return invalid;
    const bool restart = indexed && !(flags & 1);
    if (restart) {
        const uint32_t mask = wide ? UINT32_MAX : UINT16_MAX;
        const uint32_t index = flags & 2 ? read<uint32_t>(data + 4) & mask : mask;
        if (!s.restartEnabled || s.restartIndex != index) {
            REG(PC_RESTART_INDEX(A8XX, .pc_restart_index = index));
            s.restartIndex = index;
        }
    }
    if (!s.restartKnown || s.restartEnabled != restart) {
        REG(PC_CNTL(A8XX, .primitive_restart = restart));
        REG(VPC_PC_CNTL(A8XX, .primitive_restart = restart));
        s.restartKnown = true;
        s.restartEnabled = restart;
    }
    if (!indirect) {
        const uint32_t first = low(indexed ? a[3] : a[1]);
        const uint32_t base = high(indexed ? a[3] : a[2]);
        const bool vertexChanged = !s.offsetsKnown || s.firstVertex != first;
        const bool instanceChanged = !s.offsetsKnown || s.firstInstance != base;
        if (vertexChanged || instanceChanged) {
            const uint32_t offsets[] = {first, base};
            if (vertexChanged) EMIT(ib.emit_pkt4(REG_A6XX_VFD_INDEX_OFFSET, offsets, instanceChanged ? 2 : 1));
            else REG(A6XX_VFD_INSTANCE_START_OFFSET(.dword = base));
            s.firstVertex = first;
            s.firstInstance = base;
            s.offsetsKnown = true;
            s.driverParamsKnown = false;
        }
        // Turnip tu6_emit_vs_params: direct and indexed draws both have
        // draw ID zero. Only the offsets contribute to the driver vec4.
        if (s.driverWords && !s.driverParamsKnown) {
            const uint32_t params[] = {0, first, base, 0};
            EMIT(constants(ib, SB6_VS_SHADER, s.driverOffset, reinterpret_cast<const uint8_t *>(params), sizeof params));
            s.driverParamsKnown = true;
        }
        if (!indexed) return ib.emit_draw_direct(prim, high(a[1]), low(a[2]));
        return ib.emit_draw_indexed(prim, a[0], indexSize, maxIndices, high(a[2]), maxIndices);
    }
    uint64_t args = a[indexed ? 1 : 0];
    uint32_t draws = high(indexed ? a[3] : a[1]);
    const uint64_t stride = indexed ? a[4] : a[2];
    const uint32_t record = indexed ? 20 : 16;
    constexpr uint32_t maxFetch = ((1u << 20) - 1) * 4;
    if (stride < record || stride > maxFetch || !draws || ((stride | args) & 3)) return invalid;
    if ((!indexed && refs.size() != 1) || !find(indexed ? table : refs, args, (draws - 1) * stride + record)) return bounds;
    // A new indirect packet starts draw ID at zero. Do not split if the shader
    // consumes draw parameters, or use the reserved 'no params' offset for them.
    if (s.driverWords && (!s.driverOffset || draws > maxFetch / stride)) return unsupported;
    // CP_DRAW_INDIRECT_MULTI sources both offsets and the driver vec4 from GPU memory.
    s.offsetsKnown = s.driverParamsKnown = false;
    EMIT(ib.emit_pkt7(CP_WAIT_FOR_ME, nullptr, 0));
    if (!indexed) return ib.emit_draw_indirect(prim, args, draws, low(stride), s.driverOffset);
    const uint32_t init = A6XX_CP_DRAW_INDIRECT_MULTI_0_PRIM_TYPE(prim) |
        A6XX_CP_DRAW_INDIRECT_MULTI_0_SOURCE_SELECT(DI_SRC_SEL_DMA) |
        A6XX_CP_DRAW_INDIRECT_MULTI_0_VIS_CULL(IGNORE_VISIBILITY) | A6XX_CP_DRAW_INDIRECT_MULTI_0_INDEX_SIZE(indexSize);
    const uint32_t control = A6XX_CP_DRAW_INDIRECT_MULTI_1_OPCODE(INDIRECT_OP_INDEXED) |
        A6XX_CP_DRAW_INDIRECT_MULTI_1_DST_OFF(s.driverOffset);
    while (draws) {
        const uint32_t chunk = std::min(draws, maxFetch / low(stride));
        const uint32_t words[] = {init, control, chunk, low(a[0]), high(a[0]), maxIndices, low(args), high(args), low(stride)};
        EMIT(ib.emit_pkt7(CP_DRAW_INDIRECT_MULTI, words, 9));
        args += chunk * stride;
        draws -= chunk;
    }
    return NM_EMIT_OK;
}
} // namespace

NmEmitStatus draw(DrawState &s, nm::pm4_a830::A830IbBuilder &ib, const NmCommandRecord &cmd,
                  const uint8_t *payload, const NmResourceDescriptor *resources, uint32_t resourceCount) {
    const uint32_t size = cmd.payload_bytes;
    if ((size && !payload) || (resourceCount && !resources) || cmd.resource_start > resourceCount ||
        cmd.resource_count > resourceCount - cmd.resource_start) return bounds;
    const Resources table(resources, resourceCount);
    const Resources refs = table.subspan(cmd.resource_start, cmd.resource_count);
    const auto *a = cmd.inline_args;
    if (cmd.opcode == NM_CMD_BEGIN_PASS) {
        if (s.passId || !cmd.pass_id) return invalid;
        if (size != sizeof(NmRenderPassBeginPayload)) return unsupported;
        if (a[2] > 1) return invalid;
        EMIT(begin(s, ib, read<NmRenderPassBeginPayload>(payload), table, a[2] != 0));
        s.passId = cmd.pass_id;
        return NM_EMIT_OK;
    }
    if (!s.passId || cmd.pass_id != s.passId) return invalid;
    switch (cmd.opcode) {
    case NM_CMD_BARRIER: {
        if (size) return invalid;
        const bool flush = cmd.flags & NM_CMD_FLAG_REQUIRES_CACHE_FLUSH;
        const bool invalidate = cmd.flags & NM_CMD_FLAG_REQUIRES_CACHE_INVALIDATE;
        if (!flush || !invalidate) return ib.emit_barrier(flush, invalidate, flush || invalidate);
        // Turnip 0029 tu_sysmem_feedback_flush: publish attachments to texture reads.
        // Resource hazards carry stage masks and still need the full cache transition.
        if (!s.tile.va && a[4] == 1 && !a[0] && !a[1]) {
            EMIT(event(ib, CCU_CLEAN_COLOR));
            EMIT(event(ib, CCU_CLEAN_DEPTH));
            EMIT(event(ib, CACHE_INVALIDATE7));
            EMIT(event(ib, CCU_RESOLVE_CLEAN));
            EMIT(ib.emit_pkt7(CP_WAIT_MEM_WRITES, nullptr, 0));
            EMIT(ib.emit_wfi());
        } else {
            EMIT(ib.emit_barrier(true, true, true));
        }
        return ib.emit_pkt7(CP_WAIT_FOR_ME, nullptr, 0);
    }
    case NM_CMD_SET_GRAPHICS_CONSTANTS: case NM_CMD_SET_SHADER_UBO:
        return shaderData(s, ib, cmd, payload, refs);
    case NM_CMD_END_PASS:
        if (size) return invalid;
        if (s.tile.va) {
            if (s.tile.store_action == NM_STORE_ACTION_STORE) {
                EMIT(tileTransfer(ib, s.tile, true));
                EMIT(event(ib, CCU_RESOLVE_CLEAN));
            }
            EMIT(ib.emit_set_marker(RM6_BIN_RENDER_END, true));
        }
        EMIT(ib.emit_sysmem_pass_end());
        s = {};
        return NM_EMIT_OK;
    case NM_CMD_BIND_RENDER_PIPELINE:
        return pipeline(s, ib, payload, size, table);
    case NM_CMD_SET_VIEWPORT_SCISSOR: {
        constexpr uint32_t bytes = sizeof(NmViewportScissorPayload);
        if (!size || size % bytes || size / bytes > s.viewports.size()) return invalid;
        uint32_t h = 511, v = 511;
        for (uint32_t off = 0; off < size; off += bytes) {
            const auto p = read<NmViewportScissorPayload>(payload + off);
            if (p.viewport_count != size / bytes) return invalid;
            EMIT(viewport(s, ib, p));
            h = std::min(h, p.guardband_horz);
            v = std::min(v, p.guardband_vert);
        }
        return guardband(s, ib, h, v);
    }
    case NM_CMD_SET_VERTEX_BUFFERS:
        if (size != sizeof(NmVertexInputPayload)) return invalid;
        return vertices(s, ib, read<NmVertexInputPayload>(payload), table);
    case NM_CMD_SET_DEPTH_STENCIL_STATE:
        if (size != sizeof(NmDepthStencilPayload)) return invalid;
        return depth(s, ib, read<NmDepthStencilPayload>(payload));
    case NM_CMD_SET_BLEND_COLOR: {
        if (size) return invalid;
        const uint32_t rgba[] = {low(a[0]), high(a[0]), low(a[1]), high(a[1])};
        return ib.emit_pkt4(REG_A6XX_RB_BLEND_CONSTANT_RED_FP32, rgba, 4);
    }
    case NM_CMD_SET_GRAPHICS_BINDLESS:
        if (size || a[0] >= 8 || refs.size() != 1 || !find(refs, a[1], NM_A830_BINDLESS_DESC_BYTES)) return bounds;
        if (refs[0].token.kind != NM_RES_DESCRIPTOR_POOL && refs[0].token.kind != NM_RES_BUFFER) return invalid;
        return ib.emit_graphics_bindless_base(low(a[0]), a[1]);
    case NM_CMD_SET_FS_PREFETCH:
        if (size != sizeof(NmFsPrefetchPayload) || !s.pipeline) return invalid;
        return prefetch(ib, read<NmFsPrefetchPayload>(payload));
    case NM_CMD_SET_DEPTH_BIAS: {
        if (size || a[2] > 63 || high(a[1]) > 1) return invalid;
        const auto flags = low(a[2]);
        if (flags & NM_DEPTH_BIAS_FLAG_HAS_CULL_STATE) {
            s.cull = (flags >> NM_DEPTH_BIAS_CULL_SHIFT) & NM_DEPTH_BIAS_CULL_MASK;
            if (s.cull > NM_CULL_BACK) return invalid;
            s.frontCW = flags & NM_DEPTH_BIAS_FLAG_FRONT_CW;
            s.dynamicCull = true;
        }
        s.offset = flags & NM_DEPTH_BIAS_FLAG_POLY_OFFSET_EN;
        if (flags & NM_DEPTH_BIAS_FLAG_APPLY_CLIP_MODE) s.clamp = high(a[1]) != 0;
        REG(GRAS_SU_POLY_OFFSET_SCALE(A8XX, .gras_su_poly_offset_scale = fp(high(a[0]))));
        REG(GRAS_SU_POLY_OFFSET_OFFSET(A8XX, .gras_su_poly_offset_offset = fp(low(a[0]))));
        REG(GRAS_SU_POLY_OFFSET_OFFSET_CLAMP(A8XX, .gras_su_poly_offset_offset_clamp = fp(low(a[1]))));
        return raster(ib, s);
    }
    case NM_CMD_DRAW_PRIMITIVES: case NM_CMD_DRAW_INDEXED_PRIMITIVES:
    case NM_CMD_DRAW_PRIMITIVES_INDIRECT: case NM_CMD_DRAW_INDEXED_PRIMITIVES_INDIRECT:
        return geometry(ib, s, cmd, payload, table, refs);
    default: return NM_EMIT_ERR_INVALID_COMMAND_OPCODE;
    }
}
#undef ADDR
#undef REG
#undef EMIT
} // namespace adreno830
