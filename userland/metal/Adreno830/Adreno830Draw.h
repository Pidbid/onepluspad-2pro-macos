// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

#include "pm4_a830/pm4_a830.hpp"

namespace adreno830 {

struct DrawState {
    uint32_t passId = 0;
    uint32_t width = 0, height = 0;
    uint16_t formats[8]{};
    uint32_t colors = 0, depthFormat = 0;
    bool pipeline = false;
    uint32_t attributes = 0, sideband = 0;
    uint32_t cull = 0;
    bool frontCW = false, offset = false, clamp = false, dynamicCull = false;
    uint32_t driverOffset = 0, driverWords = 0;
    uint32_t vsConstants = 0, fsConstants = 0;
    NmRenderPassAttachmentDesc tile{};
};

NmEmitStatus draw(DrawState &state, nm::pm4_a830::A830IbBuilder &ib,
                  const NmCommandRecord &cmd, const uint8_t *payload,
                  const NmResourceDescriptor *resources, uint32_t resourceCount);

} // namespace adreno830
