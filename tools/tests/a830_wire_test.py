#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Compare compiled Sm8750Gpu kernel C++ and NativeMetal Rust ABI views."""
import argparse
import json
import re
import subprocess
import tempfile
from pathlib import Path

root = Path(__file__).resolve().parents[2]
parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('userland', type=Path)
args = parser.parse_args()
abi = (args.userland / 'rust/backend-xnu-adreno/src/abi.rs').resolve(strict=True)
gpu = root / 'drivers/soc/gpu/Sm8750Gpu/adreno830'
header = (gpu / 'NativeAdrenoABI.h').read_text() + (gpu.parent / 'native-metal/NativeMetalABI.h').read_text()
rust = abi.read_text()
sources = {
    'cpp': '#include <cstdio>\n#include <cstddef>\n#include "NativeAdrenoABI.h"\nint main(){\n',
    'rs': f'#![allow(dead_code)]\n#[path={json.dumps(str(abi))}] mod abi;\nuse abi::*;\nuse std::mem::*;\nfn main(){{\n',
}


def compare(label, cpp, rs, c=None):
    del c
    sources['cpp'] += f'printf("{label}=%llu\\n",(unsigned long long)({cpp}));\n'
    sources['rs'] += f'println!("{label}={{}}", {rs});\n'


records = {'Submit': 'nm_submit', 'SubmitBuffer': 'nm_submit_buffer', 'SubmitManifest': 'nm_manifest',
           'SubmitAccess': 'nm_access', 'Note': 'nm_note'}
layouts = re.findall(r'struct (NativeAdreno(?:Abi\w+|SharedStatus))\s*\{([^}]+)\}', header)
for name, body in layouts:
    if name == 'NativeAdrenoAbiFencePage':
        continue  # legacy FN page has no Rust consumer
    short = name.removeprefix('NativeAdrenoAbi')
    ct = 'struct ' + records[short] if short in records else None
    compare(name, f'sizeof({name})', f'size_of::<{name}>()', f'sizeof({ct})' if ct else None)
    compare(name+'.align', f'alignof({name})', f'align_of::<{name}>()', f'_Alignof({ct})' if ct else None)
    fields = re.findall(r'(\w+)\s*(?:\[[^]]+\])?\s*;', re.sub(r'/\*.*?\*/', '', body, flags=re.S))
    rust_fields = ["surface_gen"] if short == "SurfaceGenReply" else fields
    rb = re.search(r'pub struct '+name+r'\s*\{([^}]+)\}', rust)
    if not fields or not rb or rust_fields != re.findall(r'pub\s+(\w+):', rb[1]):
        raise SystemExit(f'field mismatch: {name} {fields} {rb and rb[1]}')
    for field, rf in zip(fields, rust_fields):
        compare(name+'.'+field, f'offsetof({name},{field})', f'offset_of!({name},{rf})',
                f'offsetof({ct},{field})' if ct else None)

methods = re.findall(r'NativeAdrenoMethod(\w+)\s*=\s*\d+', header)
if len(methods) != 20 or len(layouts) != 28:
    raise SystemExit(f'review ABI inventory: {len(methods)} methods, {len(layouts)} records')
for method in methods:
    key = re.sub('([a-z])([A-Z])', r'\1_\2', method).upper()
    compare(method, 'NativeAdrenoMethod'+method, 'method::'+key,
            'kNmMethod'+method if method in methods[16:] else None)
for line in """
AbiVersion NATIVE_ADRENO_ABI_VERSION
AbiMaxBuffers NATIVE_ADRENO_ABI_MAX_BUFFERS kNmAbiMaxBuffers
AbiMaxQueues A830_MAX_QUEUES
AbiMaxManifestAccesses NATIVE_ADRENO_ABI_MAX_MANIFEST_ACCESSES kNmAbiMaxAccesses
AbiMaxManifestLegacyAccesses NATIVE_ADRENO_ABI_MAX_MANIFEST_LEGACY_ACCESSES
AbiMetadataBytes NATIVE_ADRENO_ABI_METADATA_BYTES
AbiNoteWords NATIVE_ADRENO_NOTE_WORDS kNmNoteWords
ParamsHostImport params_flags::HOST_IMPORT
ParamsSubmitManifest params_flags::SUBMIT_MANIFEST
ParamsSubmitManifestSeed params_flags::SUBMIT_MANIFEST_SEED
ParamsStatusPage params_flags::STATUS_PAGE
ManifestFlagHasManifest manifest_flags::HAS_MANIFEST kNmManifestFlagHas
ManifestFlagComplete manifest_flags::COMPLETE kNmManifestFlagComplete
ManifestFlagHasCpuTags manifest_flags::HAS_CPU_TAGS
ManifestFlagKnownMask manifest_flags::KNOWN_MASK
AccessFlagRead access_flags::READ kNmAccessRead
AccessFlagWrite access_flags::WRITE
AccessPageCountMask access_flags::PAGE_COUNT_MASK
StatusPageType status_page::MEMORY_TYPE NM_STAT_TYPE
StatusPageMagic status_page::MAGIC NM_STAT_MAGIC
StatusPageVer status_page::VERSION
StatusIrqRetire status_page::FLAG_IRQ_RETIRE
StatusPoisoned status_page::FLAG_POISONED
StatusPreemption status_page::FLAG_PREEMPTION
""".strip().splitlines():
    label, *values = line.split()
    compare(label, 'NativeAdreno'+label, *values)
compare('priority', '2*sizeof(uint32_t)', 'size_of::<NativeAdrenoAbiPriority>()', '2*sizeof(uint32_t)')

with tempfile.TemporaryDirectory() as temp:
    views = {}
    for lang, flags in [('cpp', ['c++', '-std=c++17', '-I', gpu]),
                        ('rs', ['rustc', '--edition=2024'])]:
        path = Path(temp) / ('wire.' + lang)
        path.write_text(sources[lang] + '}\n')
        exe = path.with_suffix('')
        subprocess.run([*flags, path, '-o', exe], check=True)
        views[lang] = dict(line.split('=') for line in subprocess.check_output([exe], text=True).splitlines())
    for key, value in views['rs'].items():
        if views['cpp'][key] != value:
            raise SystemExit(f"{key}: C++ {views['cpp'][key]}, rs {value}")
    print(f"PASS A830 wire: {len(methods)} selectors, {len(layouts)-1} shared records, "
          f"{len(views['rs'])} Rust comparisons")
