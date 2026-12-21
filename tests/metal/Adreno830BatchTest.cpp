// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "Adreno830Batch.h"
#include "AdrenoPM4.h"
#include "pm4_a830/pm4_a830.hpp"
#include <algorithm>
#include <cassert>
#include <cstdio>
#include <fstream>
#include <iterator>
#include <vector>

int main(int argc, char **argv)
{
    assert(argc == 2);
    std::ifstream input(argv[1], std::ios::binary);
    std::vector<uint8_t> bytes(std::istreambuf_iterator<char>{input}, {});
    assert(!bytes.empty());
    NmA830Result result{};
    NmPm4EmitConfig cfg{262144, 4096, 32768, 128};
    auto emit = [&](uint64_t gen) {
        return nm_pm4_a830_emit_batch_inprocess(bytes.data(), bytes.size(), gen, &cfg, &result);
    };
    assert(emit(2) == NM_EMIT_ERR_ADDRESS_SPACE_GEN_MISMATCH && !result.words);
    bytes.back() ^= 1;
    assert(emit(1) == NM_EMIT_ERR_CHECKSUM_MISMATCH && !result.segments);
    bytes.back() ^= 1;
    assert(emit(1) == NM_EMIT_OK && result.segment_count == 1);
    const std::vector<uint32_t> stream(result.words, result.words + result.word_count);
    // Keep the first view live across a second emission and release out of order.
    NmA830Result pending = result;
    result = {};
    std::vector<AdrenoPM4Packet> packets(stream.size());
    size_t count = 0;
    assert(AdrenoPM4Plan(stream.data(), stream.size(), packets.data(), packets.size(), &count) == AdrenoPM4Success);
    unsigned copies = 0, signals = 0, writes = 0, polls = 0, reads = 0, clean = 0, resolve = 0;
    for (size_t i = 0; i < count; ++i) {
        const auto &p = packets[i];
        if (p.type != 7) continue;
        const auto *args = stream.data() + p.header_word + 1;
        switch (p.identifier) {
        case CP_MEM_WRITE:
            if (p.payload_words == 4) {
                assert(args[0] == 512 && args[1] == 9 && args[2] == 7 && !args[3]);
                ++signals;
            } else {
                assert(p.payload_words == 18 && args[0] == 64 && args[1] == 8);
                for (unsigned j = 2; j < 18; ++j) assert(args[j] == 0x87654321);
                ++writes;
            }
            break;
        case CP_MEMCPY:
            assert(p.payload_words == 5 && args[0] == 16 && args[1] == 64 && args[2] == 8);
            assert(args[3] == 128 && args[4] == 9 && writes == 1);
            ++copies;
            break;
        case CP_WAIT_REG_MEM:
            assert(signals == 1 && p.payload_words == 6 && args[1] == 512 && args[2] == 9 && args[3] == 7);
            ++polls;
            break;
        case CP_REG_TO_MEM:
            assert(p.payload_words == 3 && args[1] == 520 && args[2] == 9);
            ++reads;
            break;
        case CP_EVENT_WRITE7:
            assert(p.payload_words && (args[0] & 255) != CACHE_FLUSH7);
            clean += (args[0] & 255) == CACHE_CLEAN;
            resolve += (args[0] & 255) == CCU_RESOLVE_CLEAN;
            break;
        }
    }
    assert(copies == 1 && writes == 1 && signals == 1 && polls == 1 && reads == 1 && clean && resolve);

    // The terminal cache barrier may be a separate IB but never a partial packet.
    cfg.max_dwords_per_ib = uint32_t(stream.size() - 1);
    assert(emit(1) == NM_EMIT_OK && result.segment_count == 2);
    size_t offset = 0;
    for (size_t i = 0; i < result.segment_count; ++i) {
        const auto &s = result.segments[i];
        assert(s.ib_index == i && s.word_offset == offset && s.word_count && s.word_count <= cfg.max_dwords_per_ib);
        assert(AdrenoPM4Plan(result.words + offset, s.word_count, packets.data(), packets.size(), &count) == AdrenoPM4Success);
        offset += s.word_count;
    }
    assert(offset == stream.size() && std::equal(stream.begin(), stream.end(), result.words));
    assert(pending.segment_count == 1 && pending.segments[0].word_count == stream.size());
    assert(std::equal(stream.begin(), stream.end(), pending.words));
    nm_pm4_a830_result_free(&pending);
    assert(!pending.owner && !pending.words && !pending.segments && !pending.segment_count);
    nm_pm4_a830_result_free(&pending);
    assert(result.segments[1].word_offset && std::equal(stream.begin(), stream.end(), result.words));
    nm_pm4_a830_result_free(&result);
    cfg.max_segments = 1;
    assert(emit(1) != NM_EMIT_OK && !result.words && !result.segments);
    std::printf("Gen8 Rust batch: %zu dwords, checked fill/copy/event/timestamp and split boundaries\n", offset);
}
