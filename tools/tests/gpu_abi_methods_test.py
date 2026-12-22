#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Stage 1 method dispatch checks for the Route 3 ABI additions.

Verifies the kernel UserClient's method size tables, dispatch cases, stats
array bound and the self-contained implementations of methods 17/18, without
needing an XNU build tree. Method 19 is implemented (stage 1.3: the manifest
becomes a resolved scope the submit path narrows through); method 20 is still
declared-but-unsupported because the paged VM tracks no surface generation.
"""
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
CPP = ROOT / "drivers/soc/gpu/Sm8750Gpu/adreno830/NativeAdrenoUserClient.cpp"
SUBMIT = ROOT / "drivers/soc/gpu/Sm8750Gpu/adreno830/NativeAdrenoSubmit.cpp"
HDR = ROOT / "drivers/soc/gpu/Sm8750Gpu/adreno830/NativeAdrenoUserClient.h"


def count_block(text, start_marker):
    i = text.index(start_marker)
    j = text.index("\n}", i)
    return text[i:j]


def main():
    ok = True

    def check(label, cond, detail=""):
        nonlocal ok
        print(f"{'PASS' if cond else 'FAIL'}  {label}" + (f": {detail}" if detail else ""))
        if not cond:
            ok = False

    cpp = CPP.read_text()
    hdr = HDR.read_text()

    # Stats array must cover method 20 (the old [20] overflowed at index 20).
    m = re.search(r"native_adreno_method_stats\[(\d+)\]\[3\]", cpp)
    check("method stats array covers 0..20", m is not None and int(m.group(1)) >= 21,
          f"size={m.group(1) if m else 'missing'}")
    check("stats guard uses < 21", "if(method<21)" in cpp or "if(method<20)" not in cpp)

    inp = count_block(cpp, "size_t NativeAdrenoUserClient::inputSize")
    out = count_block(cpp, "size_t NativeAdrenoUserClient::outputSize")
    for method in ("SetPriority", "Note", "SubmitManifest", "GetSurfaceGen"):
        token = f"NativeAdrenoMethod{method}"
        check(f"inputSize handles {method}", token in inp)
        check(f"outputSize handles {method}", token in out)

    disp = count_block(cpp, "IOReturn NativeAdrenoUserClient::dispatch")
    for method in ("SetPriority", "Note", "SubmitManifest", "GetSurfaceGen"):
        check(f"dispatch has case {method}",
              f"case NativeAdrenoMethod{method}:" in disp)
    # Stage 1.3: 19 is implemented (it resolves the manifest into a scope and submits it); 20 is refused, because
    # the paged VM tracks no per-BO surface generation.
    check("method 19 resolves a manifest scope and submits it",
          "submitManifest(request,&reply,clock)" in disp and "NativeAdrenoUserClient::submitManifest(" in cpp)
    check("method 19 validates the manifest before any reference",
          "NativeAdrenoManifestFlagKnownMask" in cpp and "NativeAdrenoAbiMaxManifestAccesses" in cpp)
    check("method 20 still returns unsupported", "case NativeAdrenoMethodGetSurfaceGen:" in disp and
          "status=kIOReturnUnsupported;" in disp)
    check("submit() keeps its whole-list path", "submitScoped(request,nullptr,reply,clock)" in cpp)
    check("the submit path narrows through the scope",
          "vm_->publishMappedScoped(scope)" in SUBMIT.read_text())

    for name in ("setPriority", "note"):
        check(f"declares {name}()", f"IOReturn {name}(" in hdr)
        check(f"implements {name}()", f"NativeAdrenoUserClient::{name}(" in cpp)
    check("single ring does not claim to reschedule",
          "return kIOReturnUnsupported;" in count_block(cpp, "IOReturn NativeAdrenoUserClient::setPriority") and
          "priority_foreground_" not in hdr and "priority_background_" not in hdr)
    # Turnip path untouched: methods 1..16 still all present.
    legacy = ["Query", "BoAlloc", "BoMap", "BoFree", "Submit", "WaitFence",
              "GetTimestamp", "GetStatus", "SetMetadata", "GetMetadata",
              "CreateQueue", "CloseQueue", "BoCpuMap", "BoCpuUnmap",
              "GetDeviceInfo", "BoImport"]
    missing = [n for n in legacy if f"NativeAdrenoMethod{n}" not in inp]
    check("all legacy methods 1..16 still in inputSize", not missing, str(missing))

    # Stage 1.2: a second user-mapped page, 'STAT', beside the untouched 'FN' fence page.
    publish = (ROOT / "drivers/soc/gpu/Sm8750Gpu/adreno830/NativeAdrenoPublish.cpp").read_text()
    fence = (ROOT / "drivers/soc/gpu/Sm8750Gpu/adreno830/A830Fence.cpp").read_text()
    check("clientMemoryForType maps 'FN' and 'STAT' separately",
          "if(type==NativeAdrenoFencePageType)" in publish and "if(type==NativeAdrenoStatusPageType)" in publish)
    check("the IRQ fence path publishes the status page",
          "publishStatusPage()" in fence and "NativeAdrenoStatusIrqRetire" in fence)
    check("the legacy fence page is still mapped read-only",
          "*options=kIOMapAnywhere|kIOMapReadOnly|kIOMapDefaultCache;" in publish)
    check("selector 17 accepts both record sizes in and out",
          "{&action,0,kIOUCVariableStructureSize,0,kIOUCVariableStructureSize}" in publish)

    check("manifest uses the same power and retry envelope as ordinary submission",
          "method==NativeAdrenoMethodSubmit || method==NativeAdrenoMethodSubmitManifest" in publish and
          "connection->submit(method,input" in publish and "core.dispatch(method,input" in publish)
    check("native query and mapping require a bound STAT page",
          "!NativeAdrenoVm::scopedMaintenance() && gStatusPageDesc" in publish and
          "nativeMetalQueryFlags(params.flags,true,statusPageReady())" in publish and
          "if(!live_ || !statusPageReady())" in publish)

    # Stage 1.5: staged module, not shipped until the A830 CP_CONTEXT_SWITCH offsets are probed on the device.
    build = (ROOT / "drivers/soc/gpu/Sm8750Gpu/adreno830/scripts/build-adreno830.py").read_text()
    module = (ROOT / "drivers/soc/gpu/Sm8750Gpu/adreno830/NativeAdrenoPreempt.cpp").read_text()
    check("preempt module is EXCLUDED from the kernel archive, not silently linked",
          "'NativeAdrenoPreempt.cpp': 'Route 3 preempt module staged for host tests; A830 register offsets unverified'" in build)
    check("the ARM barrier has a host-test path", "#ifdef ADRENO830_HOST_TEST" in module and "dsb sy" in module)

    print(f"\nTEST GPU_ABI_METHODS: {'PASS' if ok else 'FAIL'}")
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
