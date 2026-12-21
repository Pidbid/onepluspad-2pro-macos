// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
// The planner's C layout is generation-independent. Only the two Gen8 entry
// points below are linked; no A740 command generation is used.
#include "pm4_a740/pm4_a740_cabi.h"

// Private in-process views into one emission. The XNU ABI sees only uploaded IBs.
struct NmA830Result {
    const uint32_t *words;
    const NmIbSegmentDesc *segments;
    void *owner;
    uint32_t word_count;
    uint32_t segment_count;
};

extern "C" NmEmitStatus nm_pm4_a830_emit_batch_inprocess(const uint8_t *bytes, size_t size,
    uint64_t generation, const NmPm4EmitConfig *config, NmA830Result *out);
extern "C" void nm_pm4_a830_result_free(NmA830Result *result);
