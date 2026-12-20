// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "A830SelfTest.h"

namespace Adreno830Readback {
// NativeAdrenoABI.h: BoAlloc and BoMap use 4 KiB GPU pages, not host pages.
constexpr unsigned pageShift=12;
constexpr size_t pageBytes=1u<<pageShift, pageWords=pageBytes/sizeof(uint32_t);
// A small test vector, not a hardware limit. Half the rows land on either side of the boundary.
constexpr size_t width=16, height=8, pixels=width*height, first=pageWords-pixels/2;
constexpr uint32_t guard=0;

inline uint32_t pixel(size_t i)
{
    return 0xff000000u | uint32_t(i/width)<<8 | uint32_t(i%width);
}

inline size_t encode(uint64_t base,uint32_t *out,size_t capacity)
{
    uint64_t addresses[pixels];
    uint32_t colors[pixels];
    for(size_t i=0;i<pixels;++i) {
        addresses[i]=base+(first+i)*sizeof(uint32_t);
        colors[i]=pixel(i);
    }
    return A830SelfTest::fillWords(addresses,colors,pixels,out,capacity);
}

inline bool matches(const volatile uint32_t *data)
{
    for(size_t i=0;i<2*pageWords;++i) {
        const uint32_t expected=i>=first && i<first+pixels?pixel(i-first):guard;
        if(data[i]!=expected)return false;
    }
    return true;
}
} // namespace Adreno830Readback
