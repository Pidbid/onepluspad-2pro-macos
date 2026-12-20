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
    entries = ((0, b'colored_vertex'), (1, b'colored_fragment'), (2, b'scale_and_offset'),
               (2, b'invert_texels'), (2, b'exchange_waves'), (2, b'exchange_waves_wide'),
               (1, b'sampled_fragment'), (1, b'solid_fragment'), (1, b'feedback_fragment'))
    modules = bytearray()
    version = tag(b'VERS', struct.pack('<4H', 2, 8, 4, 0))
    empty = struct.pack('<I4s', 4, b'ENDT')
    metadata = empty * len(entries)
    records = bytearray()
    for index, (stage, name) in enumerate(entries):
        source = ir
        if name.startswith(b'exchange_waves'):
            source = exchange_waves(ir, name.decode(), 24 if name.endswith(b'_wide') else 18)
        if name == b'solid_fragment':
            source = ir.replace(b'@colored_fragment', b'@solid_fragment').replace(
                b'ret <4 x float> %1', b'ret <4 x float> <float 1.0, float 0.0, float 0.0, float 1.0>').replace(
                b'<4 x float> returned %1', b'<4 x float> %1')
        if name == b'feedback_fragment':
            source = b'\n'.join(line for line in ir.splitlines() if line.startswith(b'target ')) + b'''
define <4 x float> @feedback_fragment(<4 x float> %previous) {
  %next = fadd <4 x float> %previous, <float 0.25, float 0.0, float 0.0, float 0.0>
  ret <4 x float> %next
}
!0 = !{ptr @feedback_fragment, !1, !3}
!1 = !{!2}
!2 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"float4"}
!3 = !{!4}
!4 = !{i32 0, !"air.render_target", i32 0, !"air.arg_type_name", !"float4", !"air.arg_name", !"previous"}
'''
        air = assemble(source, stage, name, compiler)
        info = tag(b'HASH', hashlib.sha256(air).digest()) + tag(b'MDSZ', struct.pack('<Q', len(air)))
        at = index * len(empty)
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


def exchange_waves(ir, name, count):
    # Keep vectors live across a barrier to force a per-PSO occupancy limit.
    body = [f'define void @{name}(ptr addrspace(1) %data, i32 %lane) {{',
            f'  %base = mul i32 %lane, {count}', '  %peer = xor i32 %lane, 64',
            f'  %dst = mul i32 %peer, {count}']
    for i in range(count):
        body += [f'  %a{i} = add i32 %base, {i}',
                 f'  %p{i} = getelementptr <4 x i32>, ptr addrspace(1) %data, i32 %a{i}',
                 f'  %v{i} = load <4 x i32>, ptr addrspace(1) %p{i}, align 16']
    body.append('  call void @air.wg.barrier(i32 1, i32 5, i32 1)')
    for i in range(count):
        body += [f'  %b{i} = add i32 %dst, {i}',
                 f'  %q{i} = getelementptr <4 x i32>, ptr addrspace(1) %data, i32 %b{i}',
                 f'  store <4 x i32> %v{i}, ptr addrspace(1) %q{i}, align 16']
    body += ['  ret void', '}', 'declare void @air.wg.barrier(i32, i32, i32) convergent',
             f'!0 = !{{ptr @{name}, !1, !2}}', '!1 = !{}', '!2 = !{!3, !4}',
             '!3 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read_write", '
             '!"air.address_space", i32 1, !"air.arg_type_name", !"uint4", !"air.arg_name", !"data"}',
             '!4 = !{i32 1, !"air.thread_index_in_threadgroup", !"air.arg_type_name", !"uint", !"air.arg_name", !"lane"}']
    return b'\n'.join(line for line in ir.splitlines() if line.startswith(b'target ')) + b'\n' + '\n'.join(body).encode()


if __name__ == '__main__':
    Path(sys.argv[2]).write_bytes(library(Path(sys.argv[1]).read_bytes(), sys.argv[3]))
