// SPDX-License-Identifier: BSD-2-Clause-Patent
// Decode with the tablet's PM4 kit, independent of the emitter's Mesa packet helpers.
#include "A830Regs.h"
#include "AdrenoPM4.h"
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <vector>

int main(int argc, char **argv)
{
    assert(argc == 5);
    const uint64_t start = std::strtoull(argv[3], nullptr, 10);
    const uint32_t value = std::strtoul(argv[4], nullptr, 10);
    const size_t expected = std::strtoul(argv[1], nullptr, 10);
    const size_t writes = (expected + 1023) / 1024;
    std::vector<uint32_t> ib(expected + 3 * writes + 1);
    FILE *file = std::fopen(argv[2], "rb");
    assert(file);
    assert(std::fread(ib.data(), sizeof(uint32_t), ib.size(), file) == ib.size());
    assert(std::fgetc(file) == EOF && !std::ferror(file));
    std::fclose(file);

    std::vector<AdrenoPM4Packet> packets(writes + 1);
    size_t count = 0;
    assert(AdrenoPM4Plan(ib.data(), ib.size(), packets.data(), packets.size(), &count) == AdrenoPM4Success);
    assert(count == packets.size());
    size_t written = 0;
    for (size_t i = 0; i < writes; ++i) {
        const auto &p = packets[i];
        assert(p.type == 7 && p.identifier == A8XX_PM4_CP_MEM_WRITE);
        assert(p.payload_words > 2 && p.payload_words <= 1026);
        const auto *payload = ib.data() + p.header_word + 1;
        const auto va = payload[0] | (uint64_t(payload[1]) << 32);
        assert(va == start + written * sizeof(uint32_t));
        for (size_t j = 2; j < p.payload_words; ++j) {
            assert(payload[j] == value);
            ++written;
        }
    }
    assert(written == expected);
    const auto &wait = packets.back();
    assert(wait.type == 7 && wait.identifier == A8XX_PM4_CP_WAIT_MEM_WRITES && !wait.payload_words);
}
