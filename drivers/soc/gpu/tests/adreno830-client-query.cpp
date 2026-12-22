// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "NativeAdrenoClient.h"
#include <cassert>

static IOReturn query(void *cookie,uint32_t method,const void *,size_t in,void *out,size_t bytes)
{
    assert(method==NativeAdrenoMethodQuery && !in && out && bytes==sizeof(NativeAdrenoAbiParams));
    *static_cast<NativeAdrenoAbiParams *>(out)=*static_cast<const NativeAdrenoAbiParams *>(cookie);
    return kIOReturnSuccess;
}

int main()
{
    NativeAdrenoAbiParams reply{NativeAdrenoAbiVersion,32,36,NativeAdrenoParamsHostImport,4096};
    NativeAdrenoTransport transport{&reply,query};
    NativeAdrenoClient client;
    auto accepts=[&](uint32_t flags) {
        reply.flags=flags;
        assert(client.open(&transport)==kIOReturnSuccess);
        NativeAdrenoAbiParams info{};
        assert(client.query(&info)==kIOReturnSuccess && info.flags==flags);
        assert(client.close()==kIOReturnSuccess);
    };
    auto rejects=[&](uint32_t flags) {
        reply.flags=flags;
        assert(client.open(&transport)==kIOReturnUnsupported && !client.isOpen());
    };
    constexpr uint32_t host=NativeAdrenoParamsHostImport;
    constexpr uint32_t tier=host|NativeAdrenoParamsGpuPrivate;
    const uint32_t manifest=nativeMetalQueryFlags(tier,true,false);
    const uint32_t stat=nativeMetalQueryFlags(tier,true,true);
    assert(manifest==(host|NativeAdrenoParamsSubmitManifest));
    assert(stat==(manifest|NativeAdrenoParamsStatusPage));
    accepts(host);
    accepts(manifest);
    accepts(stat);
    accepts(tier);
    rejects(host|NativeAdrenoParamsStatusPage);
    rejects(manifest|NativeAdrenoParamsGpuPrivate);
    rejects(stat|NativeAdrenoParamsSubmitManifestSeed);
    rejects(host|0x80000000u);
    rejects(stat|0x80000000u);
    ++reply.abi_version;
    rejects(manifest);
    reply.abi_version=NativeAdrenoAbiVersion;
    accepts(stat);
}
