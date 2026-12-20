#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build the static macOS A830 AIR compiler from read-only Git objects."""
import argparse
from concurrent.futures import ThreadPoolExecutor
import os
from pathlib import Path
import subprocess
import platform
import tomllib

ROOT = Path(__file__).resolve().parents[1]
PINS = tomllib.loads((ROOT / 'pins/native-metal.lock.toml').read_text())
AIR = Path('cpp/air-to-nir')
LIBS = (
    'src/freedreno/ir3/libfreedreno_ir3.a', 'src/freedreno/isa/libir3encode.a',
    'src/freedreno/isa/libir3decode.a', 'src/freedreno/common/libfreedreno_common.a',
    'src/compiler/nir/libnir.a', 'src/compiler/isaspec/libisaspec.a',
    'src/compiler/libcompiler.a', 'src/util/libmesa_util.a',
    'src/c11/impl/libmesa_util_c11.a', 'src/util/libmesa_util_simd.a',
    'src/util/blake3/libblake3.a',
)
OPTIONS = ('--wrap-mode=nofallback -Dbuildtype=release -Dgallium-drivers= -Dvulkan-drivers= '
           '-Dfreedreno-kmds= -Dplatforms= -Dglx=disabled -Degl=disabled -Dgbm=disabled '
           '-Dopengl=false -Dgles1=disabled -Dgles2=disabled -Dllvm=disabled -Dxmlconfig=disabled '
           '-Dshader-cache=enabled -Dtools=freedreno -Dbuild-tests=false -Dvideo-codecs= '
           '-Dvulkan-layers= -Dzstd=disabled -Dzlib=enabled').split()


def run(*args, **kwargs):
    subprocess.run(args, check=True, **kwargs)


def export(repo, rev, dest, *paths):
    with subprocess.Popen(['git', '-C', repo, 'archive', rev, *paths], stdout=subprocess.PIPE) as git:
        run('tar', '-xf', '-', '-C', dest, stdin=git.stdout)
        if git.wait():
            raise SystemExit(f'Cannot export {rev} from {repo}')


def prepare(out, mesa, native, elden):
    (out / 'mesa').mkdir(parents=True)
    export(mesa, PINS['mesa']['commit'], out / 'mesa')
    export(native, PINS['native_metal']['commit'], out, AIR / 'src', AIR / 'include')
    export(elden, PINS['elden']['commit'] + ':gpu-metal/native-metal-a830', out,
           AIR / 'src', AIR / 'include', 'patches/000*.patch')
    # Keep the compiler's reflection and cache ABI identical to the Metal plugin's.
    env = dict(os.environ, GIT_CEILING_DIRECTORIES=str(out))
    run('git', 'apply', *sorted((out / 'patches').glob('000*.patch')), cwd=out / 'mesa', env=env)
    run('git', 'apply', '--include=cpp/air-to-nir/src/*', '--include=cpp/air-to-nir/include/*',
        *sorted((ROOT / 'userland/metal/Adreno830').glob('*.patch')), cwd=out,
        env=dict(os.environ, GIT_CEILING_DIRECTORIES=str(out.parent)))


def build(out, arch, jobs):
    bld = out / arch
    triple = f'{arch}-apple-macos14.0'
    opts, tools = [], []
    env = os.environ.copy()
    if arch == 'arm64e':
        opts = ['--cross-file', ROOT / 'tools/Adreno830Cross.ini']
    else:
        env.update(CC=f'clang -target {triple}', CXX=f'clang++ -target {triple}')
        tools = ['src/freedreno/isa/ir3-disasm']
    run('meson', 'setup', bld, out / 'mesa', *opts, *OPTIONS, env=env)
    run('ninja', '-j', str(jobs), '-C', bld, *LIBS, *tools)
    cxx = ['xcrun', 'clang++', '-target', triple, '-std=c++20', '-O2', '-Wall', '-Wextra',
           '-Werror', '-DNDEBUG', '-DNM_AIR_HAS_MESA=1', '-I', out / AIR / 'include']
    for d in ('include', 'src', 'src/compiler', 'src/compiler/nir', 'src/freedreno',
              'src/freedreno/common', 'src/freedreno/ir3'):
        cxx += ['-isystem', out / 'mesa' / d]
    for d in ('src', 'src/compiler', 'src/compiler/nir', 'src/freedreno/ir3', 'src/freedreno/isa'):
        cxx += ['-isystem', bld / d]

    def compile_one(src):
        obj = bld / (src.stem + '.o')
        run(*cxx, '-c', src, '-o', obj)
        return obj

    with ThreadPoolExecutor(max_workers=jobs) as pool:
        objs = list(pool.map(compile_one, sorted((out / AIR / 'src').glob('*.cpp'))))
    run('xcrun', 'libtool', '-static', '-o', bld / 'libAdreno830Air.a',
        *objs, *(bld / lib for lib in LIBS))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ('mesa', 'native', 'elden', 'out'):
        parser.add_argument('--' + name, type=Path, required=True)
    parser.add_argument('-j', type=int, default=os.cpu_count())
    args = parser.parse_args()
    out = args.out.resolve()
    if out.exists() and any(out.iterdir()):
        parser.error('use a fresh or empty output directory')
    prepare(out, args.mesa, args.native, args.elden)
    for arch in (platform.machine(), 'arm64e'):
        build(out, arch, args.j)


if __name__ == '__main__':
    main()
