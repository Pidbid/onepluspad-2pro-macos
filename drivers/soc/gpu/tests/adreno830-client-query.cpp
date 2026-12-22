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
    assert(client.open(&transport)==kIOReturnSuccess && client.close()==kIOReturnSuccess);
    // NativeAdrenoUserClient::query advertises the private tier alongside host import.
    reply.flags|=NativeAdrenoParamsGpuPrivate;
    assert(client.open(&transport)==kIOReturnSuccess && client.info().flags==reply.flags);
    assert(client.close()==kIOReturnSuccess);
    reply.flags|=0x80000000u;
    assert(client.open(&transport)==kIOReturnUnsupported && !client.isOpen());
    reply.flags=NativeAdrenoParamsHostImport;
    ++reply.abi_version;
    assert(client.open(&transport)==kIOReturnUnsupported && !client.isOpen());
    reply.abi_version=NativeAdrenoAbiVersion;
    assert(client.open(&transport)==kIOReturnSuccess && client.close()==kIOReturnSuccess);
}
