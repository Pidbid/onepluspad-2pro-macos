#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build a private experimental A830 BOOT.BIN from a matched Linux prebuilt desktop. Never installs it."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import plistlib
import runpy
import shutil
import subprocess
import sys
import tomllib

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'image'))
import root_inputs
import trust_gate


def require(ok, reason):
    if not ok:
        raise SystemExit(reason)


def sha(path):
    with path.open('rb') as stream:
        return hashlib.file_digest(stream, 'sha256').hexdigest()


def stage_plugin(graphics, bundle, marker):
    # desktop_recipe carries staged file modes into Project. Private transfers
    # can be 0700/0600; WindowServer is not root. Keep the outer tree private.
    staged = graphics / bundle.name
    shutil.copytree(bundle, staged)
    executable = staged / 'Contents/MacOS/NativeAdrenoMetal'
    for path in staged.rglob('*'):
        if path.is_file():
            path.chmod(0o755 if path == executable else 0o644)
    published = graphics / marker.name
    shutil.copyfile(marker, published)
    published.chmod(0o644)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ('base', 'plugin', 'output'):
        parser.add_argument('--' + name, type=Path, required=True)
    pack = runpy.run_path(str(ROOT / 'tools/installer-pack'))
    parser.add_argument('--layout', choices=pack['LAYOUTS'], required=True)
    parser.add_argument('--update-only', action='store_true',
                        help='Use an update-<layout> manifest for the existing System and the new Project')
    args = parser.parse_args()
    base, plugin, out = (p.resolve() for p in (args.base, args.plugin, args.output))
    require(not out.exists() and not any(out.is_relative_to(p) for p in (ROOT, base, plugin)),
            'Choose a fresh output outside the source and inputs')
    desktop = runpy.run_path(str(ROOT / 'tools/build-support/desktop.py'))
    bundle = plugin / desktop['BUNDLE']
    contents = bundle / 'Contents'
    executable = contents / 'MacOS/NativeAdrenoMetal'
    marker = plugin / 'NativeAdrenoMetal.publish'
    require(marker.read_text().strip() == sha(executable), 'NativeMetal publication digest mismatch')
    require(not any(p.is_symlink() for p in bundle.rglob('*')), 'Expected a self-contained native bundle')
    require(plistlib.loads((contents / 'Info.plist').read_bytes()) ==
            plistlib.loads((ROOT / 'userland/metal/Adreno830/Info.plist').read_bytes()), 'Unexpected GPU plugin')
    require((contents / '_CodeSignature/CodeResources').is_file(), 'Missing code resource seal')
    source = base / 'desktop/volumes'
    disk = source / 'disk.img'
    seed = source / 'scratch-disk.img'
    prefix = 'update-' if args.update_only else 'bundle-'
    ref = json.loads((base / (prefix + args.layout) / 'install.json').read_text())
    # Starting with 0.14 the recipe stamp keys the build cache, not an update.
    # Both routes bind the actual system code to the disk via root_code().
    require(ref['layout'] == args.layout and ref['version'] == (ROOT / 'VERSION').read_text().strip() and
            ref['format'] == (pack['UPDATE_FORMAT'] if args.update_only else 2) and
            ref['disk_bytes'] == disk.stat().st_size and ref['root_code_sha256'] == pack['root_code'](disk),
            'Wrong system disk, layout or source baseline')
    if not args.update_only:
        stamp = root_inputs.recorded(source / root_inputs.STAMP)
        require(stamp and stamp['disk_stat'] == root_inputs.disk_stat(disk) and
                stamp['root_inputs_sha256'] == root_inputs.identity(False), 'Wrong system recipe or disk binding')
    require(sha(base / 'BOOT.BIN') == ref['files']['payload']['sha256'], 'Baseline payload differs from bundle')
    previous = json.loads((source / 'inventory.json').read_text())
    require(trust_gate.gate(previous, disk, seed, [base / 'BOOT.BIN'], source / 'scratch-project.img'),
            'Baseline trust inventory mismatch')
    require(previous['project_sha256'] == ref['project_sha256'], 'Baseline Project identity mismatch')

    os.umask(0o077)
    out.mkdir()
    inputs = out / 'inputs'
    inputs.mkdir()
    work = out / 'desktop/volumes'
    work.mkdir(parents=True)
    for name in ('boot-inputs', 'builder', 'wifi', 'utilities', 'rotate', 'prebuilt-host-tools'):
        shutil.copytree(base / name, out / name)
    for name in ('kernelcollection-persistent.bin', 'kernelcollection-persistent.link-version',
                 'erhai-esp.fd', 'erhai-esp.inputs.sha256', 'UniXNU.efi', 'Ext4Dxe.efi'):
        shutil.copy2(base / name, out / name)
    graphics = out / 'graphics'
    graphics.mkdir()
    for name in ('adreno-firmware', 'erhai-metal-probe'):
        shutil.copy2(base / 'graphics' / name, graphics / name)
    stage_plugin(graphics, bundle, marker)
    # The V2 principal class checks the sibling publication marker before opening IOKit.
    recipe = out / 'publish.toml'
    recipe.write_text('[[file]]\nvolume = "Project"\nsource = "graphics/NativeAdrenoMetal.publish"\n'
                      'path = "System/Library/Extensions/NativeAdrenoMetal.publish"\n')
    profile = desktop['desktop_recipe'](out, recipe, work.parent)
    shutil.copytree(source / 'tools', work / 'tools')
    os.environ['APFS_PREBUILT_DIR'] = str(out / 'prebuilt-host-tools')
    lock = tomllib.loads((ROOT / 'pins/image-tools.lock.toml').read_text())
    volumes = runpy.run_path(str(ROOT / 'tools/build-support/volumes.py'))
    os.environ['APFS_GUEST_ROOT'] = str(volumes['prepare_guest'](work, inputs, lock['guest'], need_headers=False))
    # Only a new Project volume enters the writable VM, never the installed system's disk or seed.
    subprocess.run([sys.executable, ROOT / 'image/build_volumes.py', 'Project', inputs, work,
                    '--recipe', profile], check=True)
    project = work / 'scratch-project.img'
    inv = trust_gate.scan(disk, seed, work, trust_gate.prepare_scanner(work),
                          root_inventory=source / 'root-inventory.json', project_image=project)
    paths = [r['path'] for r in inv['records'] if r['path'].startswith('/image/Project/')]
    require('/image/Project/System/Library/Extensions/NativeAdrenoMetal.bundle/Contents/MacOS/NativeAdrenoMetal'
            in paths and not any('libvulkan_freedreno' in path for path in paths), 'Unexpected GPU inventory')
    trust = work / 'graphics.trustcache'
    trust.write_bytes(trust_gate.make_trust(inv['records'], (source / 'apple.trustcache').read_bytes()))
    subprocess.run([sys.executable, ROOT / 'tools/build', 'boot', '--esp', '--persistent-data', '--reset-after', '0',
                    '--inputs', inputs, '--output', out, '--data-seed', seed, '--root-image', disk,
                    '--project-image', project, '--trust-cache', trust], check=True)
    payload = out / 'BOOT.BIN'
    require(trust_gate.gate(inv, disk, seed, [payload], project), 'Experimental payload failed the trust gate')
    require(inv['seed_sha256'] == previous['seed_sha256'] and pack['root_code'](disk) == ref['root_code_sha256'],
            'System identity changed during build')
    print(f'Private experimental payload only, not an installation package: {payload} SHA-256 {sha(payload)}')


if __name__ == '__main__':
    main()
