// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "Adreno830Fill.h"
#include <cstdio>

int main(int argc, char **argv)
{
    if (argc != 2) {
        std::fprintf(stderr, "usage: erhai-a830-fill batch.bin > fill.ib\n");
        return 1;
    }
    Adreno830Fill fill;
    if (!fill.read(argv[1])) return 1;
    nm::pm4_a830::A830IbBuilder ib(fill.ibWords);
    if (!fill.emit(fill.capturedBase, ib)) return 1;
    if (std::fwrite(ib.words().data(), sizeof(uint32_t), ib.word_count(), stdout) != ib.word_count() ||
        std::fflush(stdout) != 0) {
        std::perror("cannot write A830 IB");
        return 1;
    }
    return 0;
}
