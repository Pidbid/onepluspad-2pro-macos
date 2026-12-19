// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
// The planner's C layout is generation-independent. Only the two Gen8 entry
// points below are linked; no A740 command generation is used.
#include "pm4_a740/pm4_a740_cabi.h"

extern "C" NmEmitStatus nm_pm4_a830_emit_batch_inprocess(const uint8_t *bytes, size_t size,
    uint64_t generation, const NmPm4EmitConfig *config, NmPm4SegmentedResult *out);
extern "C" void nm_pm4_a830_result_free(NmPm4SegmentedResult *result);
