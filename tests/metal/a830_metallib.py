#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Package the public runtime_examples AIR fixture for the NativeMetal MTLB reader."""
import hashlib
from pathlib import Path
import struct
import sys


def tag(name, value):
    return struct.pack('<4sH', name, len(value)) + value


def library(air):
    # NativeMetal mtlb_parser.cpp:204-345. The three records share one module.
    if not air.startswith((b'BC\xc0\xde', b'\xde\xc0\x17\x0b')):
        raise ValueError('expected LLVM AIR bitcode')
    entries = (b'colored_vertex', b'colored_fragment', b'scale_and_offset')
    digest = hashlib.sha256(air).digest()
    info = tag(b'HASH', digest) + tag(b'OFFT', bytes(24)) + tag(b'MDSZ', struct.pack('<Q', len(air)))
    records = bytearray()
    for stage, name in enumerate(entries):
        rec = tag(b'NAME', name + b'\0') + tag(b'TYPE', bytes([stage])) + info + b'ENDT'
        records += struct.pack('<I', len(rec) + 4) + rec
    fmt = '<4sHHHBBHH9Q'
    start = struct.calcsize(fmt)
    module = start + 4 + len(records)
    header = struct.pack(fmt, b'MTLB', 0x8001, 2, 8, 0, 0x81, 26, 0, module + len(air),
                         start, len(records), module, 0, module, 0, module, len(air))
    return header + struct.pack('<I', len(entries)) + records + air


if __name__ == '__main__':
    Path(sys.argv[2]).write_bytes(library(Path(sys.argv[1]).read_bytes()))
