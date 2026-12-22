// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "Adreno830Readback.h"
#include "NativeAdrenoClient.h"
#include "Sm8750GpuInputs.h"
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <cstdio>

namespace {
using namespace Adreno830Readback;

IOReturn call(void *cookie,uint32_t method,const void *in,size_t bytes,void *out,size_t expected)
{
    size_t actual=expected;
    const auto kr=IOConnectCallStructMethod(*static_cast<io_connect_t *>(cookie),method,in,bytes,out,out?&actual:nullptr);
    if(kr || actual!=expected) {
        std::fprintf(stderr,"A830 method %u: return %#x, reply %zu/%zu\n",method,unsigned(kr),actual,expected);
        return kr?kr:kIOReturnIOError;
    }
    // open() discards unsupported replies. Report the actual wire values before validation.
    if(method==NativeAdrenoMethodQuery && out && actual==sizeof(NativeAdrenoAbiParams)) {
        const auto &reply=*static_cast<const NativeAdrenoAbiParams *>(out);
        std::fprintf(stderr,"A830 Query: ABI %u flags %#x\n",reply.abi_version,reply.flags);
    }
    return kIOReturnSuccess;
}

struct Buffer {
    uint64_t handle=0;
    uint32_t token=0;
    mach_vm_address_t address=0;

    bool map(NativeAdrenoClient &client,io_connect_t port,uint64_t va,size_t bytes,uint32_t permissions)
    {
        uint64_t mapped=0,lease=0;
        // Turnip Darwin 0005:1068-1074, 0049:324-330: ordinary BOs, outer-shareable and WC.
        if(client.allocBo(bytes,pageShift,false,&handle) || !handle ||
           client.mapBo(handle,va,permissions,0,2,&mapped) || mapped!=va ||
           client.cpuMap(handle,&token,&lease) || !token || lease!=bytes)return false;
        mach_vm_size_t length=0;
        return !IOConnectMapMemory64(port,token,mach_task_self(),&address,&length,
                                     kIOMapAnywhere|kIOMapWriteCombineCache) && address && length>=bytes;
    }

    bool release(NativeAdrenoClient &client,io_connect_t port) const
    {
        return !IOConnectUnmapMemory64(port,token,mach_task_self(),address) &&
               !client.cpuUnmap(handle,token) && !client.freeBo(handle);
    }
};

bool run(io_connect_t port)
{
    NativeAdrenoClient client;
    NativeAdrenoTransport transport{&port,call};
    NativeAdrenoAbiDeviceInfo info{};
    const auto status=client.open(&transport);
    if(status) {
        std::fprintf(stderr,"A830: client Query failed (%#x)\n",unsigned(status));
        return false;
    }
    if(client.deviceInfo(&info) || info.chip_id!=SM8750_GPU_CHIP_ID ||
       !(info.flags&NativeAdrenoDeviceClientIova))return false;
    const uint64_t base=info.va_start,limit=uint64_t{1}<<client.info().input_bits;
    if(!base || base%pageBytes || base>=limit || info.va_size>limit-base || info.va_size<3*pageBytes ||
       client.info().max_bo_bytes<2*pageBytes)return false;

    // NativeAdrenoABI.h BoMap: writable target, read-only indirect buffer. Only the IB is executable.
    const uint64_t ibVa=base+2*pageBytes;
    Buffer target,ib;
    if(!target.map(client,port,base,2*pageBytes,3) || !ib.map(client,port,ibVa,pageBytes,1))return false;
    auto *data=reinterpret_cast<volatile uint32_t *>(target.address);
    for(size_t i=0;i<2*pageWords;++i)data[i]=guard;
    const size_t words=encode(base,reinterpret_cast<uint32_t *>(ib.address),pageWords);
    uint64_t faults,suspends,afterFaults,afterSuspends,fence;
    if(!words || client.status(&faults,&suspends))return false;
    const NativeAdrenoAbiSubmitBuffer buffer{ib.handle,ibVa,words*sizeof(uint32_t)};
    // Turnip Darwin 0023:49-54: publish WC stores on the recording thread before the CP reads the IB.
    __asm__ volatile("dsb sy" ::: "memory");
    // Test budget, not a hardware limit (board/tests/test_gpu_fault_tier_recovery.cpp: FenceDeadlineNs).
    constexpr uint64_t deadlineNs=2'000'000'000;
    if(client.submit(&buffer,1,0,0,&fence) || !fence || fence>UINT32_MAX || client.waitFence(fence,deadlineNs) ||
       client.status(&afterFaults,&afterSuspends) || afterFaults!=faults || afterSuspends!=suspends)return false;
    __asm__ volatile("dsb sy" ::: "memory");
    const bool correct=matches(data);
    return ib.release(client,port) && target.release(client,port) && !client.close() && correct;
}
} // namespace

int crossPageReadback()
{
    const auto service=IOServiceGetMatchingService(kIOMainPortDefault,IOServiceMatching("AGXAccelerator"));
    if(!service) {
        std::fprintf(stderr,"A830: AGXAccelerator not found\n");
        return 1;
    }
    // Sm8750Gpu.json:25-30 binds this provider independently of the installed Metal plugin.
    io_registry_entry_t provider=IO_OBJECT_NULL;
    bool native=false;
    if(!IORegistryEntryGetParentEntry(service,kIOServicePlane,&provider)) {
        native=IOObjectConformsTo(provider,"NativeAdrenoGpuPublished");
        IOObjectRelease(provider);
    }
    io_connect_t port=IO_OBJECT_NULL;
    // Sm8750Gpu.cpp:12: the Adreno user client open type.
    const bool opened=native && !IOServiceOpen(service,mach_task_self(),0x4147,&port);
    IOObjectRelease(service);
    if(!opened) {
        std::fprintf(stderr,"A830: cannot open the tablet accelerator\n");
        return 1;
    }
    const bool ok=run(port);
    // The IB references the target indirectly. On any uncertain completion leave both BOs to
    // AGXDeviceUserClient::clientClose -> releaseAll, which waits before reclaiming storage.
    const auto closed=IOServiceClose(port);
    if(!ok || closed) {
        std::fprintf(stderr,"A830 cross-page readback failed (close=%#x)\n",unsigned(closed));
        return 1;
    }
    std::puts("PASS: A830 cross-page CP writes, fence, status and guards");
    return 0;
}
