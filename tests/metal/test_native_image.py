# SPDX-License-Identifier: BSD-2-Clause-Patent
import hashlib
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
