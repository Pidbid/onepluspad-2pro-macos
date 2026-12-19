// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "pm4_a830/pm4_a830.hpp"

struct Adreno830Fill {
    uint64_t capturedBase, offset, bytes;
    uint32_t value, ibWords;

    bool read(const char *path);
    bool emit(uint64_t base, nm::pm4_a830::A830IbBuilder &ib) const;
};
