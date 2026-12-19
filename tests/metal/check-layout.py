#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Run the x86_64 layout differential using a prepared Mesa Meson host compiler build."""
import json
import os
from pathlib import Path
import shlex
import subprocess
import sys
import tempfile
import tomllib

if len(sys.argv) != 4:
    sys.exit(f'usage: {sys.argv[0]} patched-NativeMetal Mesa-git Mesa-x86_64-build')
nm, repo, build = (Path(p).resolve() for p in sys.argv[1:])
here = Path(__file__).resolve().parent
pin = tomllib.loads((here.parents[1] / 'pins/native-metal.lock.toml').read_text())['mesa']['commit']
entry = next(e for e in json.loads((build / 'compile_commands.json').read_text())
             if e['file'].endswith('/fd6_layout.c'))
mesa = (build / entry['file']).resolve().parents[3]
fdl = mesa / 'src/freedreno/fdl'
regs = mesa / 'src/freedreno/registers'
inc = [f'-I{nm}/schema/include', f'-I{nm}/cpp/pm4-a830/include',
       f'-I{nm}/cpp/pm4-a740/third_party/mesa-registers/generated']
flags = [f for f in shlex.split(entry['command']) if f.startswith(('-I', '-D')) and f != '-DNDEBUG']


def run(*cmd, **opts):
    subprocess.run(cmd, cwd=build, check=True, **opts)


with tempfile.TemporaryDirectory() as work:
    tmp = Path(work)
    os.environ.update(TMPDIR=work, PYTHONDONTWRITEBYTECODE='1', CLANG_MODULE_CACHE_PATH=str(tmp / 'modules'))
    for name in ('fd6_layout.c', 'freedreno_layout.c', 'freedreno_layout.h'):
        ref = subprocess.check_output(['git', '-C', repo, 'show', f'{pin}:src/freedreno/fdl/{name}'])
        if (fdl / name).read_bytes() != ref:
            sys.exit(f'{name} differs from {pin}')
    xml = regs / 'adreno/a6xx_perfcntrs.xml'
    run('xmllint', '--noout', '--schema', regs / 'rules-fd.xsd', xml, regs / 'freedreno_copyright.xml',
        regs / 'adreno/adreno_common.xml', regs / 'adreno/adreno_pm4.xml')
    with (tmp / 'a6xx_perfcntrs.xml.h').open('wb') as out:
        run(sys.executable, regs / 'gen_header.py', '--validate', '--rnn', regs, '--xml', xml,
            'c-defines', stdout=out)
    for src in (fdl / 'fd6_layout.c', fdl / 'freedreno_layout.c', here / 'check-layout.c'):
        run('xcrun', 'clang', '-O2', '-std=c11', *flags, '-I', tmp, *inc, '-c', src, '-o', tmp / (src.stem + '.o'))
    run('xcrun', 'clang++', '-O2', '-std=c++20', '-Wall', '-Wextra', '-Werror', *inc,
        '-c', nm / 'cpp/pm4-a830/src/descriptors_a830.cpp', '-o', tmp / 'desc.o')
    run('xcrun', 'clang++', '-Wl,-dead_strip', *tmp.glob('*.o'), 'src/freedreno/common/libfreedreno_common.a',
        'src/util/libmesa_util.a', 'src/c11/impl/libmesa_util_c11.a', '-lz', '-lcompression', '-o', tmp / 'test')
    run(tmp / 'test')
