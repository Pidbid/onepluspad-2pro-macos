# SPDX-License-Identifier: BSD-2-Clause-Patent
import hashlib
import json
from pathlib import Path
import runpy
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]


class NativeImageTests(unittest.TestCase):
    def check_rejected(self, base, plugin, output, reason):
        result = subprocess.run([sys.executable, '-B', ROOT / 'tools/erhai-native-image.py',
                                 '--base', base, '--plugin', plugin, '--output', output,
                                 '--layout', 'android-linux-macos'], text=True, capture_output=True)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn(reason, result.stderr)

    def test_never_write_into_inputs_or_existing_output(self):
        with tempfile.TemporaryDirectory() as d:
            base, plugin, out = (Path(d) / name for name in ('build', 'graphics', 'trial'))
            for path in (base, plugin, out):
                path.mkdir()
            (out / 'BOOT.BIN').write_bytes(b'original')
            (Path(d) / 'alias').symlink_to(base)
            for dst in (base / 'work', plugin / 'work', out, Path(d) / 'alias/work'):
                self.check_rejected(base, plugin, dst, 'fresh output')
            self.assertEqual((out / 'BOOT.BIN').read_bytes(), b'original')
            self.assertFalse((base / 'work').exists())

    def test_private_transfer_remains_private_but_project_is_readable_by_windowserver(self):
        stage = runpy.run_path(str(ROOT / 'tools/erhai-native-image.py'))['stage_plugin']
        with tempfile.TemporaryDirectory() as d:
            src, graphics = Path(d) / 'input', Path(d) / 'graphics'
            graphics.mkdir(mode=0o700)
            bundle = src / 'NativeAdrenoMetal.bundle'
            marker = src / 'NativeAdrenoMetal.publish'
            exe = bundle / 'Contents/MacOS/NativeAdrenoMetal'
            files = (exe, bundle / 'Contents/Info.plist', bundle / 'Contents/_CodeSignature/CodeResources', marker)
            for f in files:
                f.parent.mkdir(parents=True, exist_ok=True)
                f.write_bytes(f.name.encode())
                f.chmod(0o700 if f == exe else 0o600)
            stage(graphics, bundle, marker)
            for f in files:
                target = graphics / f.relative_to(src)
                self.assertEqual(target.stat().st_mode & 0o777, 0o755 if f == exe else 0o644)
                self.assertEqual(target.read_bytes(), f.read_bytes())
                self.assertEqual(f.stat().st_mode & 0o077, 0)
            self.assertEqual(graphics.stat().st_mode & 0o077, 0)

    def test_update_requires_code_identity_of_the_bound_disk_before_assembly(self):
        pack = runpy.run_path(str(ROOT / 'tools/installer-pack'))
        with tempfile.TemporaryDirectory() as d:
            base, plugin, out = (Path(d) / name for name in ('build', 'graphics', 'trial'))
            contents = plugin / 'NativeAdrenoMetal.bundle/Contents'
            exe = contents / 'MacOS/NativeAdrenoMetal'
            exe.parent.mkdir(parents=True)
            exe.write_bytes(b'candidate')
            (plugin / 'NativeAdrenoMetal.publish').write_text(hashlib.sha256(exe.read_bytes()).hexdigest())
            (contents / 'Info.plist').write_bytes((ROOT / 'userland/metal/Adreno830/Info.plist').read_bytes())
            (contents / '_CodeSignature').mkdir()
            (contents / '_CodeSignature/CodeResources').touch()
            volumes = base / 'desktop/volumes'
            volumes.mkdir(parents=True)
            disk = volumes / 'disk.img'
            disk.write_bytes(b'unchanged')
            inventory = dict(root_stat=pack['disk_stat'](disk), records=[])
            (volumes / 'root-inventory.json').write_text(json.dumps(inventory))
            update = base / 'update-android-linux-macos'
            update.mkdir()
            ref = dict(format=pack['UPDATE_FORMAT'], layout='android-linux-macos',
                       version=(ROOT / 'VERSION').read_text().strip(),
                       disk_bytes=disk.stat().st_size, root_code_sha256='0' * 64)
            command = [sys.executable, '-B', ROOT / 'tools/erhai-native-image.py', '--update-only',
                       '--base', base, '--plugin', plugin, '--output', out, '--layout', ref['layout']]
            for reason in ('Wrong system disk', 'Baseline payload differs'):
                (update / 'install.json').write_text(json.dumps(ref))
                result = subprocess.run(command, text=True, capture_output=True)
                self.assertNotEqual(result.returncode, 0)
                self.assertIn(reason, result.stderr)
                self.assertFalse(out.exists())
                ref.update(root_code_sha256=pack['root_code'](disk), files={'payload': {'sha256': '0' * 64}})
                (base / 'BOOT.BIN').write_bytes(b'other payload')
            self.assertEqual(disk.read_bytes(), b'unchanged')

    def test_changed_binary_or_link_stops_before_writing(self):
        with tempfile.TemporaryDirectory() as d:
            base, plugin, out = (Path(d) / name for name in ('build', 'graphics', 'trial'))
            exe = plugin / 'NativeAdrenoMetal.bundle/Contents/MacOS/NativeAdrenoMetal'
            exe.parent.mkdir(parents=True)
            marker = plugin / 'NativeAdrenoMetal.publish'
            marker.write_text(hashlib.sha256(b'signed').hexdigest())
            exe.write_bytes(b'changed')
            self.check_rejected(base, plugin, out, 'digest mismatch')
            self.assertFalse(out.exists())
            exe.write_bytes(b'signed')
            (exe.parent / 'import').symlink_to(marker)
            self.check_rejected(base, plugin, out, 'self-contained')
            self.assertFalse(out.exists())


if __name__ == '__main__':
    unittest.main()
