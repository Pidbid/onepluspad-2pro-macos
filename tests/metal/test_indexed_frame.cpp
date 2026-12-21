// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <algorithm>
#include <array>
#include <cassert>
#include "indexed_frame.h"

using Image = std::array<unsigned char, 3840>;

static Image image(unsigned frame, size_t start = 256, size_t stride = 256)
{
    Image data;
    data.fill(0xa5);
    for (unsigned y = 0; y < 13; ++y) {
        auto row = data.begin() + start + stride * y;
        for (unsigned x = 0; x < 19; ++x) {
            std::fill_n(row + 4 * x, 4, 0);
            row[4 * x + frame] = row[4 * x + 3] = 255;
        }
    }
    return data;
}

static void paint(Image &data, unsigned left, unsigned top, unsigned w, unsigned h)
{
    for (unsigned y = top; y < top + h; ++y)
        for (unsigned x = left; x < left + w; ++x) {
            auto p = data.begin() + (y + 1) * 256 + 4 * x;
            p[0] = p[1] = 0;
            p[2] = p[3] = 255;
        }
}

int main()
{
    using namespace indexed_frame;
    static_assert(bytes == sizeof(Image));
    auto first = image(0), second = image(1);
    paint(first, 2, 3, 11, 7);
    paint(second, 7, 1, 9, 5);
    assert(mismatch(first.data(), 0) == bytes);
    assert(mismatch(second.data(), 1) == bytes);
    assert(mismatch(first.data(), 1) != bytes);
    auto reused = first;
    paint(reused, 7, 1, 9, 5);
    assert(mismatch(reused.data(), 1) != bytes);
    Image untouched;
    untouched.fill(0xa5);
    assert(mismatch(untouched.data(), 0) == offset);
    for (size_t start : {size_t(0), indexOffset}) {
        // Both bad interpretations are in bounds and leave just the clear colour.
        for (size_t i = start; i < start + 6; i += 3)
            assert(indices[i] == indices[i+1] && indices[i] == indices[i+2]);
        assert(mismatch(image(0).data(), 0) == 4 * 256 + 2 * 4);
    }
    auto shifted = image(0);
    paint(shifted, 3, 3, 11, 7);
    assert(mismatch(shifted.data(), 0) != bytes);
    auto swapped = first;
    std::swap(swapped[256], swapped[258]);
    assert(mismatch(swapped.data(), 0) == 256);
    assert(mismatch(image(0, 0).data(), 0) == 0);
    assert(mismatch(image(0, 256, 76).data(), 0) == 256 + 76);
    for (size_t i : {0u, 252u, 332u, 3576u, 3584u, 3836u}) {
        auto corrupt = second;
        corrupt[i+3] ^= 1;
        assert(mismatch(corrupt.data(), 1) == i);
    }
}
