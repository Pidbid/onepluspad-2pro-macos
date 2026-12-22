#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Check the kernel ABI header stays in sync with the Route 3 userland ABI.

Phase 1.1: the header declares method 17-20, the manifest structures and the
'STAT' status page. Those wire layouts must match the selected
rust/backend-xnu-adreno/src/abi.rs byte for byte, or a native client will be
misread by the kernel. Also verifies the legacy Turnip layout is untouched.
"""
import re
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
HEADER = ROOT / "drivers/soc/gpu/Sm8750Gpu/adreno830/NativeAdrenoABI.h"
_DEFAULT_VENDOR = ROOT / "userland/nativemetal"
_SIBLING_REPO = ROOT.parent / "NativeMetal-A830"
SOURCE = Path(sys.argv[1]) if len(sys.argv) > 1 else (_DEFAULT_VENDOR if _DEFAULT_VENDOR.is_dir() else _SIBLING_REPO)
ABI_RS = SOURCE / "rust/backend-xnu-adreno/src/abi.rs"


def main():
    ok = True

    def check(label, cond, detail=""):
        nonlocal ok
        print(f"{'PASS' if cond else 'FAIL'}  {label}" + (f": {detail}" if detail else ""))
        if not cond:
            ok = False

    header = HEADER.read_text() + (HEADER.parents[1] / "native-metal/NativeMetalABI.h").read_text()
    rs = ABI_RS.read_text()
    expected = int(sys.argv[2]) if len(sys.argv) > 2 else 2
    check("ABI version", re.search(rf"NativeAdrenoAbiVersion\s*=\s*{expected}\b", header))
    check("Rust ABI version", f"pub const NATIVE_ADRENO_ABI_VERSION: u32 = {expected};" in rs)
    slots = re.findall(r"NativeAdrenoMethod\w+\s*=\s*(\d+)\b", header)
    check("unique method IDs", len(slots) == len(set(map(int, slots))))

    # Method numbers and capability flags must match abi.rs.
    for name, value in (("SET_PRIORITY", 17), ("NOTE", 18),
                        ("SUBMIT_MANIFEST", 19), ("GET_SURFACE_GEN", 20)):
        hconst = "NativeAdrenoMethod" + name.title().replace("_", "")
        in_header = re.search(rf"{hconst}\s*=\s*{value}\b", header) is not None
        in_rs = re.search(rf"pub const {name}: u32 = {value};", rs) is not None
        check(f"method {name}={value} in kernel header", in_header)
        check(f"method {name}={value} in userland abi.rs", in_rs)

    # Wire constants that must agree exactly.
    pairs = [
        ("NativeAdrenoAbiMaxManifestAccesses", "NATIVE_ADRENO_ABI_MAX_MANIFEST_ACCESSES", 40),
        ("NativeAdrenoAbiNoteWords", "NATIVE_ADRENO_NOTE_WORDS", 30),
        ("NativeAdrenoStatusPageType", None, 0x53544154),
        ("NativeAdrenoStatusPageMagic", None, 0x41445253),
        ("NativeAdrenoStatusPageVer", None, 1),
    ]
    for hname, rname, value in pairs:
        m = re.search(rf"{hname}\s*=\s*(0x[0-9a-fA-F]+|\d+)", header)
        got = int(m.group(1), 0) if m else None
        check(f"{hname}={value}", got == value, f"got {got}")
        if rname:
            m2 = re.search(rf"{rname}:\s*usize\s*=\s*(\d+)", rs)
            rv = int(m2.group(1)) if m2 else None
            check(f"abi.rs {rname}={value}", rv == value, f"got {rv}")

    # The declared bit-4 conflict must be documented, not silently resolved.
    check("bit 4 conflict documented",
          "NativeAdrenoParamsGpuPrivate = 4" in header and
          "MemoryPressure" in header)

    # Compile the header and check the actual structure sizes.
    with tempfile.TemporaryDirectory() as td:
        src = Path(td) / "check.cpp"
        bin = Path(td) / "check"
        src.write_text(f'''#include "{HEADER}"
#include <cstdio>
int main() {{
  printf("%zu %zu %zu %zu %zu\\n",
    sizeof(NativeAdrenoAbiSubmit), sizeof(NativeAdrenoAbiSubmitManifest),
    sizeof(NativeAdrenoAbiSubmitAccess), sizeof(NativeAdrenoAbiNote),
    sizeof(NativeAdrenoSharedStatus));
  return 0;
}}
''')
        build = subprocess.run(["g++", "-std=c++17", str(src), "-o", str(bin)],
                               capture_output=True, text=True)
        check("header compiles with static_asserts", build.returncode == 0,
              build.stderr[:200])
        if build.returncode == 0:
            sizes = subprocess.check_output([str(bin)], text=True).split()
            check("structure sizes 3104/4080/24/128/64",
                  sizes == ["3104", "4080", "24", "128", "64"], " ".join(sizes))

    # Legacy layout (Turnip) is untouched: method 5 still exists with 128 buffers.
    check("legacy submit layout intact",
          "NativeAdrenoAbiMaxBuffers = 128" in header and
          "NativeAdrenoMethodSubmit = 5" in header)

    print(f"\nTEST GPU_ABI_HEADER: {'PASS' if ok else 'FAIL'}")
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
