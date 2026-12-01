#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build and stage the native macOS 27.3 WCN7860 Bluetooth runtime and trust entries on Linux."""
import hashlib
import json
import os
from pathlib import Path
import plistlib
import runpy
import shutil
import struct
import subprocess
import sys
import tarfile
import tempfile
import tomllib

PROJECT = Path(__file__).resolve().parents[2] if Path(__file__).name == 'bluetooth.py' and Path(__file__).parents[2].joinpath('pins').is_dir() else Path('/project')
SUPPORT = PROJECT / 'tools/build-support'
CODE_NAMES = ('bin/bluetoothd', 'bin/BlueTool', 'lib/QcaBTType0.dylib',
              'helpers/piano-bt-runtime-mount', 'helpers/piano-bt-probe')
REL_RUNTIME = ('bin/bluetoothd', 'bin/BlueTool', 'lib/QcaBTType0.dylib', 'bin/PianoBluetooth.runtime')
PROBE_SOURCE = PROJECT / 'userland/bluetooth'
PROBE_FILES = ('probe-main.c', 'ErhaiBLE.m', 'ErhaiBLE.h')


def _slice_arm64e(data):
    magic, = struct.unpack_from('>I', data, 0)
    if magic == 0xcafebabe:
        count, = struct.unpack_from('>I', data, 4)
        for i in range(count):
            cputype, cpusubtype, off, size, _ = struct.unpack_from('>IIIII', data, 8 + i * 20)
            if cputype == 0x0100000c and (cpusubtype & 0xffffffff) == 0x80000002:
                return data[off:off + size]
        raise ValueError('No arm64e slice found in FAT bluetoothd')
    if struct.unpack_from('<II', data, 0)[:1] == (0xfeedfacf,):
        cputype, cpusubtype = struct.unpack_from('<II', data, 4)
        if cputype == 0x0100000c and cpusubtype == 0x80000002:
            return data
    raise ValueError('Unexpected bluetoothd Mach-O format')


def _extract_entitlements(macho):
    ncmds, = struct.unpack_from('<I', macho, 16)
    at = 32
    for _ in range(ncmds):
        cmd, cmdsize = struct.unpack_from('<II', macho, at)
        if cmd == 0x1d:
            dataoff, datasize = struct.unpack_from('<II', macho, at + 8)
            blob = macho[dataoff:dataoff + datasize]
            sb_magic, _, count = struct.unpack_from('>III', blob, 0)
            if sb_magic != 0xfade0cc0:
                raise ValueError('Unexpected CS_SuperBlob magic in bluetoothd')
            for i in range(count):
                _, off = struct.unpack_from('>II', blob, 12 + i * 8)
                bmagic, blen = struct.unpack_from('>II', blob, off)
                if bmagic == 0xfade7171:
                    return blob[off + 8:off + blen]
        at += cmdsize
    raise ValueError('Original bluetoothd XML entitlements missing')


def _extract_bluetoothd_from_os(output, inputs, dest):
    volumes_mod = runpy.run_path(str(SUPPORT / 'volumes.py'))
    source_lock = tomllib.loads((PROJECT / 'pins/apple.lock.toml').read_text())
    build_pin = tomllib.loads((PROJECT / 'pins/kernel-build.lock.toml').read_text())
    version = build_pin['desktop_collection']['build']
    member = next(m for m in source_lock['member'] if m['source'] == version and m['component'] == 'OS')
    os_name = member.get('plain', member['file'])
    vol_work = output / 'desktop/volumes'
    vol_work.mkdir(parents=True, exist_ok=True)
    os_img = vol_work / 'apple' / version / os_name
    if not os_img.is_file():
        local = inputs / 'apple' / version / os_name
        if local.is_file():
            os_img.parent.mkdir(parents=True, exist_ok=True)
            os_img.symlink_to(local.resolve())
        else:
            os_img.parent.mkdir(parents=True, exist_ok=True)
            volumes_mod['stage_encrypted'](inputs / 'apple' / version, os_img.parent, member)
            if not os_img.is_file():
                fetch_lock = vol_work / 'apple.lock.toml'
                shutil.copyfile(PROJECT / 'pins/apple.lock.toml', fetch_lock)
                subprocess.run([sys.executable, PROJECT / 'tools/fetch-inputs.py', 'fetch',
                                '--lock', fetch_lock, '--cache', (vol_work / 'apple').resolve(),
                                '--source', version, '--only', member['file']], check=True)
    digest = hashlib.file_digest(os_img.open('rb'), 'sha256').hexdigest()
    if digest != member.get('plain_sha256', member['sha256']):
        raise ValueError(f'Wrong OS DMG digest for bluetoothd extraction: {os_img}')

    tools_lock = tomllib.loads((PROJECT / 'pins/image-tools.lock.toml').read_text())
    guest_root = volumes_mod['prepare_guest'](vol_work, inputs, tools_lock['guest'])
    apfs_vm = runpy.run_path(str(PROJECT / 'image/apfs_vm.py'))
    env_apfs = os.environ.get('LINUX_APFS_RW_ARCHIVE', '')
    archive = inputs / ('linux-apfs-rw-' + tools_lock['linux-apfs-rw']['commit'][:8] + '.tar.gz')
    prev_env = dict(os.environ)
    try:
        os.environ['APFS_GUEST_ROOT'] = str(guest_root)
        if archive.is_file() and not env_apfs:
            os.environ['LINUX_APFS_RW_ARCHIVE'] = str(archive)
        tools = apfs_vm['Tools'](vol_work)
        with tempfile.TemporaryDirectory(dir=dest.parent) as tmp:
            tmp_dir = Path(tmp)
            raw_tar = tmp_dir / 'bt.tar'
            with raw_tar.open('xb') as f:
                f.truncate(64 << 20)
            script = (
                'mount -t apfs -o ro /dev/vda /m\n'
                '/bin/tar -cf /dev/vdb -C /m/usr/sbin bluetoothd\n'
                'umount /m\n'
            )
            apfs_vm['job'](tools, 'extract-bluetoothd', script,
                           [(os_img, False), (raw_tar, True)], dest.parent / 'extract-bluetoothd.log')
            with tarfile.open(raw_tar) as tf:
                member_bt = tf.getmember('bluetoothd')
                staged = tmp_dir / 'bluetoothd.orig'
                with tf.extractfile(member_bt) as src_f, staged.open('wb') as dst_f:
                    shutil.copyfileobj(src_f, dst_f)
                staged.chmod(0o644)
                staged.replace(dest)
    finally:
        os.environ.clear()
        os.environ.update(prev_env)


def _container_compile():
    """Compile, darwin-ld link, and rcodesign sign inside the build container."""
    base = Path('/build')
    bt = base / 'bluetooth'
    work = bt / 'build'
    runtime = bt / 'runtime'
    native = base / 'driver-inputs/native'
    src = native / 'tooling/native/piano-bluetooth'
    sdk = Path(os.environ['MACOS_SDK'])
    tools = Path('/project/tools/build-support')
    signer = base / 'graphics-tools/rcodesign'
    cc = Path('/usr/lib/llvm-21/bin/clang')
    cflags = ['-target', 'arm64e-apple-macos14.0', '-isysroot', str(sdk),
              '-O2', '-Wall', '-Wextra', '-Werror', '-Wno-deprecated-declarations', '-fstack-protector-strong']

    def run(*args):
        subprocess.run([str(a) for a in args], check=True)

    def link(target, flags, objects):
        run(tools / 'darwin-ld', '-arch', 'arm64e', '-platform_version', 'macos', '14.0', '26.1',
            '-syslibroot', sdk, *flags, '-o', target, *objects)

    def sign(target, identifier, ent=None):
        signed = target.with_name(target.name + '.signed')
        args = [signer, 'sign', '--config-file', '/dev/null', '--binary-identifier', identifier]
        if ent is not None:
            args += ['--entitlements-xml-file', ent]
        args += [target, signed]
        run(*args)
        signed.chmod(0o755)
        signed.replace(target)

    # 1. QcaBTType0.dylib
    type0_o = work / 'Type0.o'
    run(cc, *cflags, '-fvisibility=hidden', '-I', work, '-DQBT_LAYOUT_HEADER="qbt_macos27_layout.h"',
        '-c', src / 'userland/Type0.c', '-o', type0_o)
    type0 = runtime / 'lib/QcaBTType0.dylib'
    link(type0, ['-dylib', '-install_name', '/usr/lib/QcaBTType0.dylib', '-dead_strip'], [type0_o, '-lSystem'])
    sign(type0, 'com.unixnu.piano.bluetooth.Type0')

    # 2. BlueTool
    blue_o = work / 'BlueTool.o'
    run(cc, *cflags, '-fblocks', '-c', src / 'userland/BlueTool.c', '-o', blue_o)
    blue = runtime / 'bin/BlueTool'
    link(blue, ['-e', '_main'], [blue_o, '-lSystem'])
    no_container = work / 'no-container.plist'
    no_container.write_bytes(plistlib.dumps({'com.apple.private.security.no-container': True}))
    sign(blue, 'com.unixnu.piano.bluetooth.BlueTool', no_container)

    # 3. piano-bt-runtime-mount
    mount_o = work / 'mount-runtime.o'
    run(cc, *cflags, '-c', src / 'mount-runtime.c', '-o', mount_o)
    mount = runtime / 'helpers/piano-bt-runtime-mount'
    link(mount, ['-e', '_main'], [mount_o, '-lSystem'])
    mount_ent = work / 'mount-entitlements.plist'
    mount_ent.write_bytes(plistlib.dumps({'com.apple.private.security.no-container': True,
                                          'com.apple.private.bindfs-allow': True}))
    sign(mount, 'com.unixnu.piano.bluetooth.mount', mount_ent)

    # 4. piano-bt-probe
    probe_o = work / 'probe.o'
    run(cc, *cflags, '-fobjc-arc', '-fblocks', '-Dmain=piano_discovery_main',
        '-c', src / 'probe.m', '-o', probe_o)
    ble_o, main_o = work / 'ErhaiBLE.o', work / 'probe-main.o'
    run(cc, *cflags, '-fobjc-arc', '-fblocks', '-c', PROBE_SOURCE / 'ErhaiBLE.m', '-o', ble_o)
    run(cc, *cflags, '-c', PROBE_SOURCE / 'probe-main.c', '-o', main_o)
    probe = runtime / 'helpers/piano-bt-probe'
    link(probe, ['-e', '_main'],
         [main_o, probe_o, ble_o, '-framework', 'Foundation', '-framework', 'IOBluetooth', '-framework', 'CoreBluetooth', '-lobjc', '-lSystem'])
    probe_ent = work / 'probe-entitlements.plist'
    probe_ent.write_bytes(plistlib.dumps({'com.apple.private.security.no-container': True,
                                          'com.apple.private.tcc.allow': ['kTCCServiceBluetoothAlways']}))
    sign(probe, 'com.unixnu.piano.bluetooth.probe', probe_ent)

    # 5. bluetoothd (patched on host, signed inside container preserving original identifier & entitlements)
    daemon = runtime / 'bin/bluetoothd'
    shutil.copyfile(work / 'bluetoothd.patched', daemon)
    sign(daemon, 'com.apple.bluetoothd', work / 'bluetoothd.entitlements.plist')


def _runtime_version(src_dir):
    pin = tomllib.loads((PROJECT / 'pins/kernel-build.lock.toml').read_text())
    image_lock = tomllib.loads((PROJECT / 'pins/image-tools.lock.toml').read_text())
    h = hashlib.sha256()
    h.update(Path(__file__).read_bytes())
    h.update(repr(pin['desktop_collection']).encode())
    h.update(repr(pin['signer']).encode())
    h.update(repr(pin['mac_sdk']).encode())
    h.update(repr(image_lock['native-desktop-recipe']).encode())
    for name in PROBE_FILES:
        h.update(name.encode() + b'\0' + (PROBE_SOURCE / name).read_bytes() + b'\0')
    for p in sorted(src_dir.rglob('*')):
        if p.is_file() and '__pycache__' not in p.parts and p.suffix != '.pyc':
            h.update(p.relative_to(src_dir).as_posix().encode() + b'\0' + p.read_bytes() + b'\0')
    return h.hexdigest()


def _tar_dir(tar, arcname):
    info = tarfile.TarInfo(arcname)
    info.type = tarfile.DIRTYPE
    info.mode = 0o755
    info.uid = info.gid = info.mtime = 0
    info.uname, info.gname = 'root', 'wheel'
    tar.addfile(info)


def install_entries(root):
    entries = [
        (root / 'private/var/piano/bluetooth-path1/bin/bluetoothd', 0o755),
        (root / 'private/var/piano/bluetooth-path1/bin/BlueTool', 0o755),
        (root / 'private/var/piano/bluetooth-path1/lib/QcaBTType0.dylib', 0o755),
        (root / 'private/var/piano/bluetooth-path1/bin/PianoBluetooth.runtime', 0o644),
        (root / 'private/var/piano/bluetooth-path1/runtime.sha256', 0o644),
        (root / 'usr/local/libexec/piano-bluetooth-start', 0o755),
        (root / 'usr/local/libexec/piano-bt-runtime-mount', 0o755),
        (root / 'usr/local/libexec/piano-bt-probe', 0o755),
        (root / 'Library/LaunchDaemons/com.unixnu.piano-bluetooth-path1.plist', 0o644),
    ]
    return entries


def trust(output, original):
    sys.path[:0] = [str(output / 'driver-inputs/native/tooling/k27'), str(PROJECT / 'image')]
    os.environ['PIANO_K27_TREE'] = str(output)
    stage = runpy.run_path(str(output / 'driver-inputs/native/tooling/k27/stage-soft-metal.py'))
    inst = output / 'bluetooth/install'
    bins = [
        inst / 'private/var/piano/bluetooth-path1/bin/bluetoothd',
        inst / 'private/var/piano/bluetooth-path1/bin/BlueTool',
        inst / 'private/var/piano/bluetooth-path1/lib/QcaBTType0.dylib',
        inst / 'usr/local/libexec/piano-bt-runtime-mount',
        inst / 'usr/local/libexec/piano-bt-probe',
    ]
    hashes = [stage['cdhash'](p) for p in bins]
    if not all(hashes) or len(set(hashes)) != len(bins):
        raise ValueError('Missing or duplicate Bluetooth runtime executable CDHash')

    def modules(data):
        count, = struct.unpack_from('<I', data)
        offsets = struct.unpack_from(f'<{count}I', data, 4)
        return [data[a:b] for a, b in zip(offsets, (*offsets[1:], len(data)))]

    result = stage['trust_bundle'](hashes, original)
    return original if modules(result)[0] in modules(original) else result


def artifacts(output, inputs, build):
    native = output / 'driver-inputs/native'
    if not native.is_dir():
        image_lock = tomllib.loads((PROJECT / 'pins/image-tools.lock.toml').read_text())
        pin = image_lock['native-desktop-recipe']
        build['checkout']('native', {'url': pin['git'], 'commit': pin['commit']}, inputs, native)
    src = native / 'tooling/native/piano-bluetooth'
    bt = output / 'bluetooth'
    work = bt / 'build'
    runtime = bt / 'runtime'
    install = bt / 'install'
    version = _runtime_version(src)
    stamp = bt / '.runtime-version'
    if stamp.is_file() and stamp.read_text() == version and (bt / 'install.tar').is_file() and all(p.is_file() for p, _ in install_entries(install)):
        return install

    # Ensure rcodesign is available cleanly before invoking container build.
    tools_dir = output / 'graphics-tools'
    tools_dir.mkdir(exist_ok=True)
    if not (tools_dir / 'rcodesign').is_file():
        signer = build['PIN']['signer']
        archive = tools_dir / signer['filename']
        build['stage_file'](signer, inputs, archive)
        with tarfile.open(archive) as tar:
            member, = [m for m in tar.getmembers() if m.isfile() and Path(m.name).name == 'rcodesign']
            with tar.extractfile(member) as s, (tools_dir / 'rcodesign').open('wb') as d:
                shutil.copyfileobj(s, d)
        (tools_dir / 'rcodesign').chmod(0o755)

    for d in (bt, work, runtime, *(runtime / sub for sub in ('bin', 'lib', 'helpers'))):
        d.mkdir(parents=True, exist_ok=True)

    orig = bt / 'bluetoothd.orig'
    if not orig.is_file():
        _extract_bluetoothd_from_os(output, inputs, orig)

    sys.dont_write_bytecode = True
    patcher_dir = str(src / 'patcher')
    if patcher_dir not in sys.path:
        sys.path.insert(0, patcher_dir)
    import native_macos27 as nbt

    thin = work / 'bluetoothd.arm64e'
    thin.write_bytes(_slice_arm64e(orig.read_bytes()))
    image = nbt.NativeImage(thin)
    entitlements_xml = _extract_entitlements(thin.read_bytes())
    plistlib.loads(entitlements_xml)
    (work / 'bluetoothd.entitlements.plist').write_bytes(entitlements_xml)
    (work / 'qbt_macos27_layout.h').write_text(nbt.layout_header())
    patched = image.vendor_routing().volatile_root_keys().h4_shutdown().capability_adapter()
    (work / 'bluetoothd.patched').write_bytes(patched.data)

    build['graphics_compile'](output, inputs, 'bluetooth.py')

    daemon = runtime / 'bin/bluetoothd'
    final_img = nbt.ios._inspect.Image(daemon)
    if final_img.uuid != nbt.ORIGINAL_UUID or final_img.subtype != 0x80000002:
        raise ValueError('Signed bluetoothd ABI or UUID changed')
    if final_img.data.count(nbt.NATIVE_DYLIB + b'\0') != 1:
        raise ValueError('bluetoothd capability dylib load command missing')
    if plistlib.loads(_extract_entitlements(daemon.read_bytes())) != plistlib.loads(entitlements_xml):
        raise ValueError('Signed bluetoothd entitlements differ from original')

    def sha256_file(p):
        return hashlib.sha256(p.read_bytes()).hexdigest()

    pin = tomllib.loads((PROJECT / 'pins/kernel-build.lock.toml').read_text())
    build_id = pin['desktop_collection']['build']
    marker = runtime / 'bin/PianoBluetooth.runtime'
    marker.write_text(json.dumps({
        'format': 1, 'build': build_id, 'native_input_sha256': nbt.ORIGINAL_SHA256,
        'files': {n: sha256_file(runtime / n) for n in CODE_NAMES[:3]},
    }, sort_keys=True) + '\n')
    marker.chmod(0o644)
    (runtime / 'runtime.sha256').write_text(
        ''.join(f'{sha256_file(runtime / n)}  {n}\n' for n in REL_RUNTIME))
    (runtime / 'runtime.sha256').chmod(0o644)

    # Assemble Data overlay tree + install.tar atomically
    if install.exists():
        shutil.rmtree(install)
    bt_root = install / 'private/var/piano/bluetooth-path1'
    for sub in ('bin', 'lib'):
        (bt_root / sub).mkdir(parents=True, exist_ok=True)
    libexec = install / 'usr/local/libexec'
    libexec.mkdir(parents=True, exist_ok=True)
    daemons = install / 'Library/LaunchDaemons'
    daemons.mkdir(parents=True, exist_ok=True)

    shutil.copyfile(runtime / 'bin/bluetoothd', bt_root / 'bin/bluetoothd')
    shutil.copyfile(runtime / 'bin/BlueTool', bt_root / 'bin/BlueTool')
    shutil.copyfile(runtime / 'lib/QcaBTType0.dylib', bt_root / 'lib/QcaBTType0.dylib')
    shutil.copyfile(marker, bt_root / 'bin/PianoBluetooth.runtime')
    shutil.copyfile(runtime / 'runtime.sha256', bt_root / 'runtime.sha256')
    start_sh = (src / 'start-runtime.sh').read_text()
    old_bootout = '''for service in com.apple.bluetoothd com.apple.BlueTool; do
    if /bin/launchctl print "system/$service" >/dev/null 2>&1; then
        /bin/launchctl bootout "system/$service" || {
            printf 'piano-bt-path1 runtime: service=%s bootout_failed=1\\n' "$service"
            exit 1
        }
    fi
done'''
    new_bootout = '''for service in com.apple.bluetoothd com.apple.BlueTool; do
    if /bin/launchctl print "system/$service" >/dev/null 2>&1; then
        /bin/launchctl bootout "system/$service" || {
            printf 'piano-bt-path1 runtime: service=%s bootout_failed=1\\n' "$service"
            exit 1
        }
        w=0
        while [ "$w" -lt 25 ] && /bin/launchctl print "system/$service" >/dev/null 2>&1; do
            w=$((w + 1))
            /bin/sleep 0.2
        done
    fi
done'''
    old_bootstrap = '''for service in com.apple.BlueTool com.apple.bluetoothd; do
    /bin/launchctl bootstrap system "/System/Library/LaunchDaemons/$service.plist" || {
        printf 'piano-bt-path1 runtime: service=%s bootstrap_failed=1\\n' "$service"
        exit 1
    }
done'''
    new_bootstrap = '''for service in com.apple.BlueTool com.apple.bluetoothd; do
    /bin/launchctl enable "system/$service" >/dev/null 2>&1 || true
    ok=0
    b=0
    while [ "$b" -lt 5 ]; do
        if /bin/launchctl print "system/$service" >/dev/null 2>&1 || \
           /bin/launchctl bootstrap system "/System/Library/LaunchDaemons/$service.plist"; then
            ok=1
            break
        fi
        b=$((b + 1))
        /bin/sleep 1
    done
    if [ "$ok" != 1 ]; then
        printf 'piano-bt-path1 runtime: service=%s bootstrap_failed=1\\n' "$service"
        exit 1
    fi
done'''
    if old_bootout not in start_sh or old_bootstrap not in start_sh:
        raise ValueError('Upstream start-runtime.sh layout changed; update bootout/bootstrap sync patch')
    (libexec / 'piano-bluetooth-start').write_text(
        start_sh.replace(old_bootout, new_bootout, 1).replace(old_bootstrap, new_bootstrap, 1))
    shutil.copyfile(runtime / 'helpers/piano-bt-runtime-mount', libexec / 'piano-bt-runtime-mount')
    shutil.copyfile(runtime / 'helpers/piano-bt-probe', libexec / 'piano-bt-probe')
    shutil.copyfile(src / 'com.unixnu.piano-bluetooth-path1.plist',
                    daemons / 'com.unixnu.piano-bluetooth-path1.plist')

    for p, mode in install_entries(install):
        p.chmod(mode)

    tar_tmp = bt / 'install.tar.tmp'
    with tarfile.open(tar_tmp, 'w') as tar:
        for d in ('private/var/piano',
                  'private/var/piano/bluetooth-path1',
                  'private/var/piano/bluetooth-path1/bin',
                  'private/var/piano/bluetooth-path1/lib',
                  'usr/local/libexec'):
            _tar_dir(tar, d)
        for p, mode in install_entries(install):
            info = tar.gettarinfo(str(p), arcname=str(p.relative_to(install)))
            info.uid = info.gid = info.mtime = 0
            info.uname, info.gname = 'root', 'wheel'
            info.mode = mode
            with p.open('rb') as data:
                tar.addfile(info, data)
    tar_tmp.replace(bt / 'install.tar')
    stamp.write_text(version)
    return install


if __name__ == '__main__':
    _container_compile()
