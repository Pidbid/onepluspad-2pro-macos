/* SPDX-License-Identifier: MIT */
/* Route 3 (stage 1.5): the backported A6XX/A7XX CP context-switch module, exercised against a register peer. No device register is
 * touched: this checks the record/info layouts, the keepalive ordering around the trigger, the STOP-bit completion handshake, the
 * timeout and idle-stuck predicate, the switch log and the recovery/restart paths. The module is EXCLUDED from the kext until the A830
 * offsets are verified; the host test is the acceptance gate for that later move. */
#include "NativeAdrenoPreempt.h"
#include <cassert>
#include <cstdio>
#include <cstring>
#include <vector>

namespace {
unsigned checks;
#define EXPECT(x) do {assert(x);++checks;} while(0)

struct Peer {
    uint32_t cntl=0,status=0,rptr=0,wptr=0;
    uint64_t now=0;
    bool fail_write=false,fail_gmu=false,fail_barrier=false,fail_read=false;
    std::vector<uint32_t> order;   /* register dwords and keepalive votes, in the order the driver wrote them */
};
int write32(void *v,uint32_t reg,uint32_t value)
{
    Peer &p=*static_cast<Peer *>(v);
    p.order.push_back(reg);
    if(p.fail_write)return 1;
    if(reg==0x08a0)p.cntl=value;
    return 0;
}
int read32(void *v,uint32_t reg,uint32_t *out)
{
    Peer &p=*static_cast<Peer *>(v);
    if(p.fail_read)return 1;
    if(!out)return 1;
    *out=reg==0x08a0?p.cntl:reg==0x0210?p.status:reg==0x0806?p.rptr:reg==0x0807?p.wptr:0;
    return 0;
}
int barrier(void *v) {Peer &p=*static_cast<Peer *>(v);p.order.push_back(0xffff);return p.fail_barrier?1:0;}
int gmu(void *v,uint32_t reg,uint32_t value)
{
    Peer &p=*static_cast<Peer *>(v);
    assert(reg==0x1f8c4);
    p.order.push_back(value?0xaabb:0xccdd);
    return p.fail_gmu?1:0;
}
uint64_t now(void *v) {return static_cast<Peer *>(v)->now;}
uint32_t word(const uint8_t *p,unsigned at)
{return uint32_t(p[at])|uint32_t(p[at+1])<<8|uint32_t(p[at+2])<<16|uint32_t(p[at+3])<<24;}

struct Rig {
    Peer peer;
    NativeAdrenoPreempt p;
    uint8_t r0[64]{},r1[64]{},s0[32]{},s1[32]{};
    NativeAdrenoPreemptRings rings{{0x10000,0x20000},{0x30000,0x40000},{r0,r1},{s0,s1}};
    NativeAdrenoPreemptIo io{&peer,write32,read32,barrier,&peer,gmu};
    Rig() {EXPECT(!p.attach(&io,rings,0,now,&peer));}
};
}

int main()
{
    /* Validation before any register is touched. */
    {
        Peer peer;
        NativeAdrenoPreempt p;
        uint8_t r[64]{},s[32]{};
        NativeAdrenoPreemptRings rings{{0x10000,0x20000},{0x30000,0x40000},{r,r},{s,s}};
        NativeAdrenoPreemptIo io{&peer,write32,read32,barrier,&peer,gmu};
        NativeAdrenoPreemptIo noWrite{&peer,nullptr,read32,barrier,&peer,gmu};
        NativeAdrenoPreemptRings noRecord=rings;noRecord.record[1]=0;
        EXPECT(p.attach(&noWrite,rings,0,now,&peer)==kIOReturnBadArgument);
        EXPECT(p.attach(&io,rings,2,now,&peer)==kIOReturnBadArgument);
        EXPECT(p.attach(&io,noRecord,0,now,&peer)==kIOReturnBadArgument);
        peer.fail_write=true;
        EXPECT(p.attach(&io,rings,0,now,&peer)==kIOReturnIOError && !p.attached());
        peer.fail_write=false;
        EXPECT(!p.attach(&io,rings,0,now,&peer));
        EXPECT(p.attach(&io,rings,0,now,&peer)==kIOReturnBusy);
    }
    /* The record and SMMU info layouts are the CP's ABI: only the write pointer may be given again. */
    {
        uint8_t rec[64]{};
        EXPECT(NativeAdrenoPreempt::writeRecord(rec,UINT64_C(0x100000),0x8004,0x8104,0x1234,0x55));
        EXPECT(word(rec,0)==0xAE399D6Eu && word(rec,4)==0 && word(rec,8)==0 && word(rec,16)==0x1234 &&
               word(rec,20)==0 && word(rec,24)==0x55 && word(rec,32)==0x8004 && word(rec,36)==0 && word(rec,40)==0x100000 &&
               word(rec,44)==0 && word(rec,48)==0 && word(rec,52)==0 && word(rec,56)==0x8104);
        EXPECT(NativeAdrenoPreempt::recordWptr(rec)==0x55 && NativeAdrenoPreempt::recordWord(rec,16)==0x1234 &&
               !NativeAdrenoPreempt::recordWord(rec,64) && NativeAdrenoPreempt::recordWord(nullptr,0)==0);
        EXPECT(NativeAdrenoPreempt::setRecordWptr(rec,0x99) && NativeAdrenoPreempt::recordWptr(rec)==0x99 &&
               word(rec,16)==0x1234 && word(rec,0)==0xAE399D6Eu);
        EXPECT(!NativeAdrenoPreempt::writeRecord(nullptr,1,1,1,1,1) && !NativeAdrenoPreempt::setRecordWptr(nullptr,1));
        uint8_t info[32]{};
        EXPECT(NativeAdrenoPreempt::writeSmmuInfo(info,UINT64_C(0x200000),7,0x4c01));
        EXPECT(word(info,0)==0x241350d5u && word(info,8)==0x200000 && word(info,12)==0 && word(info,16)==7 &&
               word(info,20)==0x4c01 && word(info,24)==0);
        EXPECT(!NativeAdrenoPreempt::writeSmmuInfo(nullptr,1,0,0) && !NativeAdrenoPreempt::writeSmmuInfo(info,0,0,0));
    }
    /* A switch: the keepalive vote comes before any restore register, and the STOP word carries LEVEL, SKIP and USES_GMEM. */
    {
        Rig rig;
        rig.peer.order.clear();
        rig.peer.now=1000;   /* a zero timestamp means "no clock" in the reference; start at a real one */
        const uint32_t switches=native_adreno_switch_count;
        EXPECT(!rig.p.trigger(0,true) && !rig.p.trigger(2,true));   /* the loaded ring and an unknown one */
        EXPECT(rig.p.trigger(1,true) && rig.p.inFlight() && rig.p.target()==1 && rig.p.next()==1);
        EXPECT(!rig.peer.order.empty() && rig.peer.order.front()==0xaabb &&   /* the keepalive vote precedes every register */
               rig.peer.order.back()==0x08a0 && rig.peer.cntl==(1u|1u<<6|1u<<8|1u<<9));
        EXPECT(rig.p.readCntl()==rig.peer.cntl && !rig.p.complete() && rig.p.stats().faulted==0);
        EXPECT(native_adreno_switch_count==switches+1);
        EXPECT(native_adreno_switch_log[switches&(NativeAdrenoSwitchLogRows-1)][0]==switches+1 &&
               (native_adreno_switch_log[switches&(NativeAdrenoSwitchLogRows-1)][5]&0xff)==0);
        rig.peer.now=41000;
        EXPECT(!rig.p.timedOut(1000000));
        rig.peer.cntl&=~1u;   /* the CP cleared STOP */
        EXPECT(rig.p.complete() && rig.p.loaded()==1 && !rig.p.inFlight() && rig.p.stats().completed==1 &&
               rig.p.stats().last_us==40000);
        EXPECT(rig.peer.order.back()!=0xccdd);   /* the vote stays until releaseKeepalive() */
        EXPECT(rig.p.releaseKeepalive() && rig.peer.order.size()>=2 && rig.peer.order[rig.peer.order.size()-2]==0xccdd);
        EXPECT(!rig.p.detach());
    }
    /* Timeout, the idle-stuck predicate, restart and a refused register write. */
    {
        Rig rig;
        EXPECT(rig.p.trigger(1,true));
        rig.peer.now+=1000001;
        EXPECT(rig.p.timedOut(1000000));
        const uint32_t progress[6]={1,2,3,4,5,6};
        rig.p.noteTimeout(progress);
        EXPECT(rig.p.stats().faulted==1 && rig.p.inFlight());   /* a timeout logs and closes the event; only restart clears STOP */
        const uint32_t row=(native_adreno_switch_count-1)&(NativeAdrenoSwitchLogRows-1);
        EXPECT((native_adreno_switch_log[row][5]>>16)==2 && native_adreno_switch_log[row][28]==1 &&
               native_adreno_switch_log[row][33]==6);
        rig.peer.cntl=1;rig.peer.status=0;rig.peer.rptr=7;rig.peer.wptr=7;
        uint32_t hw=0;
        EXPECT(rig.p.idleStuck(&hw) && hw==7);
        rig.peer.status=2;
        EXPECT(!rig.p.idleStuck(&hw));
        rig.peer.status=0;rig.peer.wptr=8;
        EXPECT(!rig.p.idleStuck(&hw));
        rig.p.restart(1);
        EXPECT(!rig.p.inFlight() && rig.p.loaded()==1 && rig.peer.order.size()>=2 && rig.peer.order[rig.peer.order.size()-2]==0xccdd);
        rig.peer.status=0;rig.peer.fail_write=true;
        EXPECT(!rig.p.trigger(0,true) && !rig.p.inFlight() && rig.peer.order.size()>=2 &&
               rig.peer.order[rig.peer.order.size()-2]==0xccdd && rig.p.stats().faulted==2);
        rig.peer.fail_write=false;
        EXPECT(!rig.p.detach() && !rig.p.attached());
    }
    std::printf("PASS: Route 3 preempt (stage 1.5) %u checks: record/SMMU-info layouts, keepalive ordering, LEVEL|USES_GMEM|SKIP|STOP, "
                "pending completion, switch log, timeout progress, idle-stuck predicate, restart and refused writes\n",checks);
    return 0;
}
