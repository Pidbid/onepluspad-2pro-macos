// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

#include "pm4_a830/pm4_a830.hpp"

namespace adreno830 {

struct ComputeState {
    bool bound = false;
    uint32_t constlen = 0;
    uint32_t linearLocalId = 0xfc;
    uint32_t tileWidth = 4;
    uint32_t tileHeight = 0; // zero selects the Gen8 local-size-dependent layout
    uint64_t uboBase[16]{};
};

NmEmitStatus compute(ComputeState &state, nm::pm4_a830::A830IbBuilder &ib,
                     const NmCommandRecord &cmd, const uint8_t *payload,
                     const NmResourceDescriptor *resources, uint32_t resourceCount);

} // namespace adreno830
