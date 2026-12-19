# SPDX-License-Identifier: BSD-2-Clause-Patent
import hashlib
from pathlib import Path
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
