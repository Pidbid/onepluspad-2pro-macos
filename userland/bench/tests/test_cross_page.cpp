// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "Adreno830Readback.h"
#include "A830Regs.h"
#include "AdrenoPM4.h"
#include <cassert>
#include <initializer_list>

int main()
{
    using namespace Adreno830Readback;
    // Crossing 4 GiB must carry into the high address word, not wrap onto the first page.
    constexpr uint64_t boundary=1ull<<32;
    uint32_t ib[pageWords],data[2*pageWords]{};
    const size_t words=encode(boundary-pageBytes,ib,pageWords);
    AdrenoPM4Packet packets[pixels+1];
    size_t count=0;
    assert(AdrenoPM4Plan(ib,words,packets,pixels+1,&count)==AdrenoPM4Success && count==pixels+1);
    for(size_t i=0;i<pixels;++i) {
        const auto &p=packets[i];
        assert(p.type==7 && p.identifier==A8XX_PM4_CP_MEM_WRITE && p.payload_words==3);
        const auto *w=ib+p.header_word+1;
        const uint64_t addr=w[0]|(uint64_t(w[1])<<32);
        assert(addr==boundary-(pixels/2)*4+i*4);
        assert(w[2]==(0xff000000u|uint32_t(i/width)<<8|uint32_t(i%width)));
        data[(addr-(boundary-pageBytes))/4]=w[2];
    }
    assert(packets[pixels].type==7 && packets[pixels].identifier==A8XX_PM4_CP_WAIT_MEM_WRITES &&
           !packets[pixels].payload_words);
    assert(matches(data));
    for(size_t at:{first-1,pageWords-1,pageWords,first+pixels}) {
        data[at]^=1;
        assert(!matches(data));
        data[at]^=1;
    }
}
