// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace indexed_frame {
// Odd dimensions leave padding even with a 256-byte row stride.
constexpr size_t width = 19, height = 13, offset = 256, pitch = 256, bytes = offset + height * pitch + 256;
constexpr unsigned char guard = 0xa5;
// Ignoring the byte offset or treating it as an index count selects two degenerate triangles.
constexpr uint16_t indices[] = {0,0,0,0,0,0, 0,1,2,2,1,3, 0,0,0,0,0,0};
constexpr size_t indexOffset = 6 * sizeof(uint16_t);

// Return the first mismatching word's byte offset, including the guards and every row's padding.
inline size_t mismatch(const unsigned char *data, unsigned frame)
{
    constexpr unsigned char padding[] = {guard, guard, guard, guard};
    constexpr unsigned char bgra[][4] = {{255,0,0,255}, {0,255,0,255}, {0,0,255,255}};
    for (size_t i = 0; i < bytes; i += 4) {
        const unsigned char *expected = padding;
        if (i >= offset && i < offset + height * pitch && (i - offset) % pitch < width * 4) {
            size_t x = (i - offset) % pitch / 4, y = (i - offset) / pitch;
            bool red = frame ? (x >= 7 && x < 16 && y >= 1 && y < 6) : (x >= 2 && x < 13 && y >= 3 && y < 10);
            expected = bgra[red ? 2 : frame];
        }
        if (std::memcmp(data + i, expected, 4)) return i;
    }
    return bytes;
}
}
