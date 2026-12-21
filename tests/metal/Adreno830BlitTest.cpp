// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "Adreno830Blit.h"

#include <cassert>
#include <cstring>
#include <map>
#include <vector>

namespace {
using IB = nm::pm4_a830::A830IbBuilder;
using Regs = std::map<uint32_t, uint32_t>;
constexpr uint64_t a = 0x123400000ull, b = 0x234500000ull;
constexpr uint64_t pair(uint32_t x, uint32_t y) { return x | (uint64_t(y) << 32); }
uint64_t addr(const Regs &r, uint32_t i) { return pair(r.at(i), r.at(i + 1)); }

// Independent decoder: numeric addresses and opcodes from Mesa XML, no pack
// helpers or assumptions about how many type-4 writes form a register block.
struct Stream {
    std::vector<Regs> launches;
    std::vector<std::vector<uint32_t>> writes, copies;
    std::vector<unsigned> fences;
    bool cpReady = false;
    explicit Stream(const IB &ib) {
        Regs r;
        unsigned idle = 0;
        const auto &words = ib.words();
        for (size_t i = 0; i < words.size();) {
            const uint32_t h = words.at(i++);
            if ((h >> 28) == 4) {
                const uint32_t n = h & 127, reg = (h >> 8) & 0x3ffff;
                assert(n && (std::popcount(h & 255) & 1) && (std::popcount((h >> 8) & 0xfffff) & 1));
                for (uint32_t j = 0; j < n; ++j) r[reg + j] = words.at(i++);
                continue;
            }
            assert((h >> 28) == 7 && (std::popcount(h & 65535) & 1) && (std::popcount((h >> 16) & 255) & 1));
            const uint32_t n = h & 0x3fff;
            assert(i + n <= words.size());
            switch ((h >> 16) & 127) {
            case 0x26: assert(!n); ++idle; cpReady = false; break;
            case 0x13: assert(!n && idle); cpReady = true; break;
            case 0x12: assert(!n); break;
            case 0x46: assert(n >= 1); break;
            case 0x65: assert(n == 1 && words[i] == 12); break;
            case 0x3d: assert(n >= 3); writes.emplace_back(words.begin()+i, words.begin()+i+n); break;
            case 0x75: assert(cpReady && n == 5); copies.emplace_back(words.begin()+i, words.begin()+i+n); break;
            case 0x2c:
                assert(n == 1 && words[i] == 3);
                assert(r.at(0x8500) == r.at(0x8c00) && !r.count(0x8400));
                assert(r.at(0xb2d2) == (1u << 29) && r.count(0x8c01) && r.count(0xa9bf));
                launches.push_back(r);
                fences.push_back(idle);
                break;
            default: assert(false);
            }
            i += n;
        }
    }
};

NmResourceDescriptor resource(uint64_t base, uint64_t size, uint16_t layout = 0,
                              uint32_t w = 0, uint32_t h = 0, uint32_t stride = 0) {
    NmResourceDescriptor r{};
    r.token.kind = w ? NM_RES_TEXTURE_2D : NM_RES_BUFFER;
    r.gpu_addr.va = base;
    r.gpu_addr.size_bytes = size;
    r.visibility.gpu_access_mask = 3;
    r.visibility.capability_flags = NM_VIS_UBWC_APPROVED_BY_BACKEND;
    r.layout = layout;
    r.pixel_format = w ? NM_FMT_BGRA8_UNORM : NM_FMT_NONE;
    r.width = w; r.height = h; r.stride_bytes = stride;
    return r;
}

void testBuffers() {
    NmResourceDescriptor r[] = {resource(a, 0x200000), resource(b, 0x200000)};
    IB ib;
    NmCommandRecord c{};
    c.opcode = 20; c.resource_start = 1; c.resource_count = 1;
    auto &v = c.inline_args;
    v[0] = b + 4; v[1] = 12; v[2] = 0x87654321;
    auto run = [&] { ib.clear(); return adreno830::blit(ib, c, nullptr, r, 2); };
    assert(run() == NM_EMIT_OK);
    Stream small(ib);
    assert(small.writes.size() == 1 && (small.writes[0] == std::vector<uint32_t>{uint32_t(b+4), 2, 0x87654321, 0x87654321, 0x87654321}));
    v[1] = 60 + 3 * 65536 + 12;
    assert(run() == NM_EMIT_OK);
    Stream bulk(ib);
    assert(bulk.writes.at(0).size() == 17 && bulk.launches.size() == 2);
    assert(addr(bulk.launches[0], 0x8c18) == b + 64 && bulk.launches[0].at(0x8506) == 0x23fff);
    assert(bulk.launches[0].at(0x8c2c) == v[2] && (bulk.launches[0].at(0x8c17) & 255) == 75);
    assert(addr(bulk.launches[1], 0x8c18) == b + 64 + 3 * 65536 && bulk.launches[1].at(0x8506) == 2);
    v[1] = 0x200000; assert(run() == NM_EMIT_ERR_BOUNDS_OVERFLOW && !ib.word_count());
    v[1] = 7; assert(run() == NM_EMIT_ERR_INVALID_ALIGNMENT);
    c.opcode = 21; c.resource_count = c.resource_start = 0;
    v[0] = b + 4; v[1] = a + 8; v[2] = 0x100004; v[3] = 1; v[4] = 0;
    assert(run() == NM_EMIT_OK);
    Stream copy(ib);
    assert(copy.copies.size() == 2);
    assert((copy.copies[0] == std::vector<uint32_t>{0x40000, uint32_t(b+4), 2, uint32_t(a+8), 1}));
    assert((copy.copies[1] == std::vector<uint32_t>{1, uint32_t(b+4+0x100000), 2, uint32_t(a+8+0x100000), 1}));
    // Decode the exact byte intervals, including a short final row and 64-bit addresses.
    v[0] = b + 64; v[1] = a + 128;
    for (uint32_t bytes : {4096u, 262144u, 3 * 262144u + 64u}) {
        v[2] = bytes;
        assert(run() == NM_EMIT_OK);
        Stream aligned(ib);
        assert(aligned.copies.empty());
        uint64_t covered = 0;
        for (const auto &regs : aligned.launches) {
            assert((regs.at(0x8c17) & 255) == 131 && (regs.at(0xb2c0) & 255) == 131);
            assert(addr(regs, 0xb2c2) == v[0] + covered && addr(regs, 0x8c18) == v[1] + covered);
            assert(!regs.at(0x8501) && !regs.at(0x8503) && !regs.at(0x8505));
            const auto br = regs.at(0x8506);
            const auto width = (br & 0xffff) + 1, height = (br >> 16) + 1;
            assert(regs.at(0x8502) == (width - 1) << 8 && regs.at(0x8504) == (height - 1) << 8);
            assert(regs.at(0xb2c4) == (width * 16) << 3 && regs.at(0x8c1a) * 64 == width * 16);
            covered += uint64_t(width) * height * 16;
        }
        assert(covered == bytes);
    }
    v[2] = 0x200000 - 64;
    assert(run() == NM_EMIT_ERR_BOUNDS_OVERFLOW && !ib.word_count());
    v[2] = 4096; v[4] = 1; v[1] = b + 128;
    assert(run() == NM_EMIT_ERR_INVALID_ARGUMENT && !ib.word_count());
    v[4] = 0;
    v[0] = b + 63; v[1] = a + 5; v[2] = 16384;
    assert(run() == NM_EMIT_OK);
    Stream unaligned(ib);
    assert(unaligned.launches.size() == 2 && unaligned.copies.empty());
    assert(unaligned.launches[0].at(0x8501) == 63 << 8 && unaligned.launches[0].at(0x8505) == 5);
    assert(addr(unaligned.launches[1], 0xb2c2) == b + 16384);
    assert(addr(unaligned.launches[1], 0x8c18) + unaligned.launches[1].at(0x8506) + 1 == a + 5 + 16384);
    v[4] = 1ull << 32; assert(run() != NM_EMIT_OK);
    v[4] = 1; v[1] = b + 8; assert(run() != NM_EMIT_OK);
    v[4] = 0; v[1] = a; v[2] = UINT64_MAX; assert(run() != NM_EMIT_OK);
    v[2] = 16; r[0].visibility.gpu_access_mask = 1; assert(run() != NM_EMIT_OK);
    r[0].visibility.gpu_access_mask = 3; r[0].gpu_addr.va = v[1] = UINT64_MAX - 7;
    assert(run() != NM_EMIT_OK && !ib.word_count());
}

void testTexture() {
    NmResourceDescriptor r[] = {resource(a, 320 * 32, 0, 64, 32, 320), resource(b, 12288, 1, 64, 32, 256)};
    IB ib;
    NmCommandRecord c{};
    c.opcode = 24;
    auto &v = c.inline_args;
    v[0] = a; v[1] = b; v[2] = pair(64, 32); v[3] = pair(320, 256); v[4] = pair(80 | (80 << 16), 1 << 16);
    auto run = [&] { ib.clear(); return adreno830::blit(ib, c, nullptr, r, 2); };
    assert(run() == NM_EMIT_OK);
    NmResourceDescriptor aliases[] = {r[0], r[1], r[1]};
    aliases[2].token.kind = NM_RES_TEXTURE_VIEW;
    aliases[2].token.id = 42;
    IB copy;
    assert(adreno830::blit(copy, c, nullptr, aliases, 3) == NM_EMIT_OK && copy.words() == ib.words());
    aliases[2].visibility.capability_flags |= NM_VIS_EXTERNAL_SHARED;
    copy.clear();
    assert(adreno830::blit(copy, c, nullptr, aliases, 3) == NM_EMIT_ERR_INVALID_ARGUMENT && !copy.word_count());
    Stream toFlags(ib);
    const auto &d = toFlags.launches.at(0);
    assert(d.at(0xb2c0) == 0x500430 && d.at(0xb2c4) == (320 << 3));
    assert(d.at(0x8c17) == 0x1330 && d.at(0x8c1a) == 4 && addr(d, 0x8c18) == b + 4096);
    assert(addr(d, 0x8c20) == b && d.at(0x8c22) == 0x4001);
    v[0] = b; v[1] = a; v[3] = pair(256, 320); v[4] = pair(80 | (80 << 16), 1);
    assert(run() == NM_EMIT_OK);
    Stream fromFlags(ib);
    const auto &s = fromFlags.launches.at(0);
    assert(addr(s, 0xb2ca) == b && s.at(0xb2cc) == 0x4001 && addr(s, 0xb2c2) == b + 4096);
    assert(s.at(0xb2c0) == 0x501330 && s.at(0x8c17) == 0x430);
    --r[1].gpu_addr.size_bytes; assert(run() == NM_EMIT_ERR_BOUNDS_OVERFLOW);
    ++r[1].gpu_addr.size_bytes; r[1].visibility.capability_flags |= NM_VIS_EXTERNAL_SHARED; assert(run() != NM_EMIT_OK);
    r[1].visibility.capability_flags = NM_VIS_UBWC_APPROVED_BY_BACKEND;
    v[3] = pair(320, 256); assert(run() != NM_EMIT_OK);
    c.opcode = 25; c.resource_start = 1; c.resource_count = 1;
    r[1] = resource(b, 8192, 3, 64, 32, 256);
    v[1] = pair(64, 32); v[2] = pair(256, 80 | (3 << 16)); v[3] = pair(1, 2); v[4] = pair(3, 4);
    assert(run() == NM_EMIT_OK);
    Stream clear(ib);
    const auto &t = clear.launches.at(0);
    assert(t.at(0x8c17) == 0x330 && t.at(0x8c00) == 0xf03080 && t.at(0x8506) == 0x1f003f);
    for (uint32_t i = 0; i < 4; ++i) assert(t.at(0x8c2c + i) == i + 1);
    v[2] ^= 1ull << 48; assert(run() != NM_EMIT_OK);
    v[2] ^= 1ull << 48; r[1].gpu_addr.size_bytes = 8191; assert(run() != NM_EMIT_OK);
    c.resource_start = UINT32_MAX; assert(run() != NM_EMIT_OK);
}

void testRegion() {
    NmResourceDescriptor r[] = {resource(a, 276), resource(b, 8192, 3, 64, 32, 256)};
    NmBufferTextureCopyPayload p{a, b, 8192, 128, 256, 64, 32, 7, 9, 5, 3, 80, 3, 0};
    NmCommandRecord c{};
    c.opcode = 22; c.payload_bytes = sizeof(p);
    IB ib;
    auto run = [&] {
        ib.clear();
        uint8_t unaligned[sizeof(p)+1];
        std::memcpy(unaligned + 1, &p, sizeof(p));
        c.inline_args[0] = p.buf_va; c.inline_args[1] = p.tex_va;
        return adreno830::blit(ib, c, unaligned + 1, r, 2);
    };
    assert(run() == NM_EMIT_OK);
    Stream upload(ib);
    const auto &u = upload.launches.at(0);
    assert(u.at(0x8505) == 0x90007 && u.at(0x8506) == 0xb000b && u.at(0x8502) == 4 << 8);
    c.opcode = 23;
    assert(run() == NM_EMIT_OK);
    NmResourceDescriptor aliases[] = {r[1], r[0], r[1]};
    aliases[0].token.kind = NM_RES_TEXTURE_VIEW;
    aliases[0].token.id = 42;
    IB copy;
    auto aliasCopy = [&] {
        copy.clear();
        return adreno830::blit(copy, c, reinterpret_cast<const uint8_t *>(&p), aliases, 3);
    };
    assert(aliasCopy() == NM_EMIT_OK && copy.words() == ib.words());
    aliases[0].stride_bytes += 64;
    assert(aliasCopy() == NM_EMIT_ERR_INVALID_ARGUMENT && !copy.word_count());
    aliases[0].stride_bytes -= 64;
    ++aliases[0].gpu_addr.address_space_generation;
    assert(aliasCopy() == NM_EMIT_ERR_INVALID_ARGUMENT && !copy.word_count());
    Stream download(ib);
    const auto &d = download.launches.at(0);
    assert(d.at(0x8501) == 7 << 8 && d.at(0x8503) == 9 << 8 && d.at(0x8506) == 0x20004);
    assert(addr(d, 0xb2c2) == b && addr(d, 0x8c18) == a);
    --r[0].gpu_addr.size_bytes; assert(run() != NM_EMIT_OK);
    p.buf_bytes_per_row = 24; p.buf_va += 4;
    assert(run() == NM_EMIT_OK);
    Stream rebased(ib);
    assert(rebased.launches.size() == 3 && rebased.launches.at(2).at(0x8505) == 13);
    r[1].layout = p.tex_layout = 0;
    assert(run() == NM_EMIT_OK);
    Stream rows(ib);
    assert(rows.copies.size() == 3 && rows.copies[2][0] == 5);
    assert(pair(rows.copies[2][1], rows.copies[2][2]) == b + 11 * 256 + 28);
    assert(pair(rows.copies[2][3], rows.copies[2][4]) == a + 52);
    p.origin_x = UINT32_MAX; assert(run() != NM_EMIT_OK);
    p.origin_x = 7; p.tex_size_bytes = UINT64_MAX; assert(run() != NM_EMIT_OK);
    p.tex_size_bytes = 8192; p.buf_bytes_per_row = 19; assert(run() != NM_EMIT_OK);
    p.buf_bytes_per_row = 20; p.flags = 1; assert(run() != NM_EMIT_OK);
    p.flags = 0; --c.payload_bytes; assert(run() != NM_EMIT_OK);

    // metal-plan/examples/emit_layer8a_batch.rs: 64x32 region at (16,16)
    // in a 128x128 RG16F UBWC surface, byte-aligned serialized payload.
    r[0] = resource(a, 8192);
    r[1] = resource(b, 69632, 1, 128, 128, 512);
    r[1].pixel_format = NM_FMT_RG16_FLOAT;
    p = {a, b, 69632, 256, 512, 128, 128, 16, 16, 64, 32, 65, 1, 0};
    c.payload_bytes = sizeof(p);
    assert(run() == NM_EMIT_OK);
    Stream fpRead(ib);
    assert(addr(fpRead.launches.at(0), 0xb2c2) == b + 4096);
    assert(fpRead.launches.at(0).at(0xb2c0) == 0x501345);
    assert(fpRead.launches.at(0).at(0x8504) == 47 << 8);
    c.opcode = 22;
    assert(run() == NM_EMIT_OK);
    Stream fpWrite(ib);
    assert(fpWrite.launches.at(0).at(0x8506) == 0x2f004f);
    assert(fpWrite.launches.at(0).at(0x8c17) == 0x1345);
    assert(fpWrite.launches.at(0).at(0xa9bf) & 1);
}

void testMipmaps() {
    auto r = resource(a, 8192, 0, 17, 9, 192);
    NmMipmapGenPayload p{a, 8192, 17, 9, 192, 4096, 80, 0, 3, 2, 6, 0};
    NmCommandRecord c{};
    c.opcode = 26; c.resource_count = 1; c.payload_bytes = sizeof(p);
    c.inline_args[0] = a; c.inline_args[1] = pair(3, 2);
    IB ib;
    auto run = [&] {
        ib.clear();
        return adreno830::blit(ib, c, reinterpret_cast<const uint8_t *>(&p), &r, 1);
    };
    assert(run() == NM_EMIT_OK);
    Stream mip(ib);
    assert(mip.launches.size() == 4 && mip.fences[2] > mip.fences[1]);
    const auto &l = mip.launches[0];
    assert((l.at(0xb2c0) & 0x10000) && l.at(0x8502) == 16 << 8 && l.at(0x8504) == 8 << 8);
    assert(l.at(0x8506) == 0x30007 && l.at(0x8c1a) == 2 && addr(l, 0x8c18) == a + 192 * 9);
    assert(addr(mip.launches[3], 0xb2c2) == a + 4096 + 192 * 9);
    assert(addr(mip.launches[3], 0x8c18) == a + 4096 + 192 * 9 + 128 * 4);
    IB tiny(3);
    assert(adreno830::blit(tiny, c, reinterpret_cast<const uint8_t *>(&p), &r, 1) == NM_EMIT_ERR_OUT_OF_CAPACITY);
    --p.layer_size_bytes; assert(run() != NM_EMIT_OK); ++p.layer_size_bytes;
    --r.gpu_addr.size_bytes; --p.total_size_bytes; assert(run() != NM_EMIT_OK);
    ++r.gpu_addr.size_bytes; ++p.total_size_bytes;
    p.pixel_format = r.pixel_format = NM_FMT_RGBA8_UINT; assert(run() == NM_EMIT_ERR_UNSUPPORTED_FEATURE);
    p.pixel_format = r.pixel_format = NM_FMT_RGBA8_UNORM_SRGB; assert(run() == NM_EMIT_OK);
    Stream srgb(ib);
    assert((srgb.launches.at(0).at(0x8c17) & 0x2000) && (srgb.launches.at(0).at(0xb2c0) & 0x2000));
}
} // namespace

int main() {
    testBuffers();
    testTexture();
    testRegion();
    testMipmaps();
}
