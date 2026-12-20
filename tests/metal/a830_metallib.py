#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Package the public runtime_examples AIR fixture for the NativeMetal MTLB reader."""
import hashlib
from pathlib import Path
import struct
import re
import subprocess
import sys


def tag(name, value):
    return struct.pack('<4sH', name, len(value)) + value


def assemble(ir, stage, name, compiler):
    # Keep the shader bodies intact, but export only this function. The pinned
    # fixture has more than one kernel and fragment in its named metadata.
    node = re.search(rb'^!(\d+) = !\{ptr @' + name + rb',', ir, re.M)
    if not node:
        raise ValueError(f'missing AIR metadata for {name!r}')
    kind = (b'vertex', b'fragment', b'kernel')[stage]
    ir = re.sub(rb'^!air\.(vertex|fragment|kernel) = .*$', b'', ir, flags=re.M)
    ir += b'\n!air.' + kind + b' = !{!' + node[1] + b'}\n'
    return subprocess.check_output([compiler, '-o', '-', '-'], input=ir)


def library(ir, compiler):
    # Executable MTLB: disjoint per-function modules and two metadata sections.
    # See metal2vulkan-air/src/container/mtlb.rs and NativeMetal mtlb_parser.cpp.
    entries = (b'colored_vertex', b'colored_fragment', b'scale_and_offset')
    modules = bytearray()
    version = tag(b'VERS', struct.pack('<4H', 2, 8, 4, 0))
    empty = struct.pack('<I4s', 4, b'ENDT')
    metadata = empty * len(entries)
    records = bytearray()
    for stage, name in enumerate(entries):
        air = assemble(ir, stage, name, compiler)
        info = tag(b'HASH', hashlib.sha256(air).digest()) + tag(b'MDSZ', struct.pack('<Q', len(air)))
        at = stage * len(empty)
        offsets = tag(b'OFFT', struct.pack('<3Q', at, at, len(modules)))
        modules.extend(air)
        rec = tag(b'NAME', name + b'\0') + tag(b'TYPE', bytes([stage])) + info + offsets + version + b'ENDT'
        records += struct.pack('<I', len(rec) + 4) + rec
    fmt = '<4sHHHBBHH9Q'
    start = struct.calcsize(fmt)
    public = start + 4 + len(records) + 4  # function count and extended-header ENDT
    private = public + len(metadata)
    module = private + len(metadata)
    size = len(modules)
    header = struct.pack(fmt, b'MTLB', 0x8001, 2, 8, 0, 0x81, 26, 0, module + size,
                         start, len(records), public, len(metadata), private, len(metadata), module, size)
    return b''.join((header, struct.pack('<I', len(entries)), records, b'ENDT', metadata, metadata, modules))


if __name__ == '__main__':
    Path(sys.argv[2]).write_bytes(library(Path(sys.argv[1]).read_bytes(), sys.argv[3]))
