// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

#include "pm4_a830/pm4_a830.hpp"

namespace adreno830 {
// payload points at this record's bytes, not the batch payload base.
NmEmitStatus blit(nm::pm4_a830::A830IbBuilder &ib, const NmCommandRecord &cmd,
                  const uint8_t *payload, const NmResourceDescriptor *resources,
                  uint32_t resourceCount);
} // namespace adreno830
