// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

#include "pm4_a830/pm4_a830.hpp"

#include <array>

extern "C" bool nm_a830_single_tile(uint32_t width, uint32_t height, uint16_t format, uint16_t layout);

namespace adreno830 {

struct DrawState {
    uint32_t passId = 0;
    uint32_t width = 0, height = 0;
    uint16_t formats[8]{};
    uint32_t colors = 0, depthFormat = 0;
    bool pipeline = false;
    uint32_t attributes = 0, sideband = 0;
    uint32_t vertexBuffers[8][4]{}, fetch[16]{}, dest[8]{};
    uint32_t varyingDisable[4]{}, interp[8]{}, replace[8]{};
    uint32_t cull = 0;
    bool frontCW = false, offset = false, clamp = false, dynamicCull = false;
    bool restartKnown = false, restartEnabled = false, offsetsKnown = false;
    bool driverParamsKnown = false;
    uint32_t restartIndex = 0, firstVertex = 0, firstInstance = 0;
    uint32_t driverOffset = 0, driverWords = 0;
    uint32_t vsConstants = 0, fsConstants = 0;
    struct Viewport {
        std::array<uint32_t, 6> transform;
        std::array<uint32_t, 2> scissor;
    };
    std::array<Viewport, 16> viewports{};
    uint32_t guardband = 0;
    NmRenderPassAttachmentDesc tile{};
};

NmEmitStatus draw(DrawState &state, nm::pm4_a830::A830IbBuilder &ib,
                  const NmCommandRecord &cmd, const uint8_t *payload,
                  const NmResourceDescriptor *resources, uint32_t resourceCount);

} // namespace adreno830
