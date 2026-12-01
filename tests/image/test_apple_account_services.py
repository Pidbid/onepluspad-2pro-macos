#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Check fresh Data overlays and desktop boot policy without private Apple inputs."""
from contextlib import redirect_stderr, redirect_stdout
import hashlib
import io
import json
from pathlib import Path
import plistlib
import runpy
import struct
import subprocess
import sys
import tarfile
import tempfile
import unittest
from unittest.mock import Mock, patch

REPO = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(REPO / 'image'))
import build_volumes
import seed_settings as seed
import trust_gate

APSD = 'com.apple.apsd'
ACTIVATION = 'com.apple.mobileactivationd'
CRYPTEX = 'com.apple.security.cryptexd'
JOB = 'Library/LaunchDaemons/org.erhai.offline-services.plist'
DENY = 'k27-deny-exec=/usr/libexec/'
SERVICES = 'watchdogd,/usr/libexec/PerfPowerServices'


def data_archive(options, *, auto_login=True, recipe_override=False, inherited_apsd=False):
    settings = {'user': 'erhai', 'password': 'test-only', 'auto_login': auto_login, **options}
    overrides = {ACTIVATION: True, 'org.example.untouched': False}
    if inherited_apsd:
        overrides[APSD] = True
    previous = plistlib.dumps(overrides)
    with tempfile.TemporaryDirectory() as tmp:
        base = Path(tmp)
        recipe = {}
        originals = {seed.DISABLED: previous}
        if recipe_override:
            (base / 'disabled.plist').write_bytes(previous)
            recipe = {'base': base, 'file': [
                {'volume': 'Data', 'source': 'disabled.plist', 'path': seed.DISABLED}]}
            originals = {}
        archive = base / 'data.tar'
        build_volumes.overlay(archive, 'Data', recipe, settings, originals)
        with tarfile.open(archive) as tar:
            disabled = plistlib.loads(tar.extractfile(seed.DISABLED).read())
            job = plistlib.loads(tar.extractfile(JOB).read()) if JOB in tar.getnames() else None
    return disabled, job


class AppleAccountServices(unittest.TestCase):
    def test_opt_in_removes_inherited_disables_and_keeps_unrelated_jobs(self):
        for auto in (True, False):
            for override in (True, False):
                with self.subTest(auto_login=auto, recipe_override=override):
                    disabled, job = data_archive({'apple_account_services': True}, auto_login=auto,
                                                 recipe_override=override, inherited_apsd=True)
                    self.assertNotIn(APSD, disabled)
                    self.assertNotIn(ACTIVATION, disabled)
                    self.assertIs(disabled['org.example.untouched'], False)
                    if auto:
                        self.assertIs(disabled[CRYPTEX], True)
                        self.assertIs(disabled['com.apple.watchdogd'], True)
                        self.assertIs(job['RunAtLoad'], True)
                        self.assertEqual(job['ProgramArguments'][2:], [CRYPTEX])
                    else:
                        self.assertIsNone(job)

    def test_default_retains_offline_policy(self):
        for options in ({}, {'apple_account_services': False}):
            with self.subTest(options=options):
                disabled, job = data_archive(options)
                self.assertIs(disabled[APSD], True)
                self.assertIs(disabled[ACTIVATION], True)
                self.assertIs(disabled[CRYPTEX], True)
                self.assertEqual(job['ProgramArguments'][2:], [CRYPTEX, APSD])

    def test_boot_always_emits_an_explicit_deny_list(self):
        for options, names in (({}, 'mobileactivationd,/usr/libexec/' + SERVICES),
                               ({'apple_account_services': False}, 'mobileactivationd,/usr/libexec/' + SERVICES),
                               ({'apple_account_services': True}, SERVICES)):
            with self.subTest(options=options):
                self.assertEqual(seed.desktop_exec_deny(options), DENY + names)

    def test_rejects_non_boolean_recipe_values(self):
        for value in ('false', 0, 1):
            with self.subTest(value=value):
                with self.assertRaisesRegex(ValueError, 'apple_account_services'):
                    data_archive({'apple_account_services': value})
                with self.assertRaisesRegex(ValueError, 'apple_account_services'):
                    seed.desktop_exec_deny({'apple_account_services': value})


class BuildEntryPoints(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.work = Path(tmp.name)
        self.output = self.work / 'build'
        self.memory = self.work / 'erhai-memory.json'
        self.memory.write_text('{"granted": [[0, 8589934592]]}')
        self.recipe = self.work / 'private.toml'
        self.recipe.write_text('[settings]\napple_account_services = true\n')
        self.main = runpy.run_path(str(REPO / 'tools/build'))['main']
        self.run = Mock()

    def invoke(self, target, *args, **dependencies):
        argv = ['tools/build', target, '--output', self.output, '--inputs', self.work, *args]
        with patch.object(sys, 'argv', list(map(str, argv))), \
                patch.dict(self.main.__globals__, run=self.run, **dependencies), \
                redirect_stdout(io.StringIO()):
            self.main()

    def test_desktop_forwards_the_combined_recipe_matching_the_seed(self):
        volumes = self.output / 'desktop/volumes'
        (self.output / 'graphics-tools').mkdir(parents=True)
        (self.output / 'graphics-tools/rcodesign').touch()
        # Replace component builds, preserving the actual desktop-to-boot command line.
        modules = Mock()
        modules.run_path.return_value = {'artifacts': Mock(), 'build': Mock(return_value=volumes)}
        self.invoke('desktop', '--recipe', self.recipe, runpy=modules, graphics=Mock())
        args = self.run.call_args.args
        self.assertEqual(args[2], 'boot')
        self.assertEqual(args[args.index('--data-seed') + 1], volumes / 'scratch-data.img')
        self.assertEqual(args[args.index('--recipe') + 1], volumes.parent / 'desktop.toml')

    def test_boot_rejects_a_recipe_without_a_data_seed(self):
        with redirect_stderr(io.StringIO()) as message, self.assertRaises(SystemExit) as stopped:
            self.invoke('boot', '--recipe', self.recipe)
        self.assertEqual(stopped.exception.code, 2)
        self.assertIn('--recipe', message.getvalue())
        self.run.assert_not_called()

    def test_standalone_volume_cache_tracks_account_policy_across_retries(self):
        build = runpy.run_path(str(REPO / 'tools/build-support/volumes.py'))['build']
        fixture = self.work / 'fixture'
        pins = fixture / 'pins'
        pins.mkdir(parents=True)
        (pins / 'apple.lock.toml').write_text('member = []')
        for name in ('kernel-build.lock.toml', 'image-tools.lock.toml'):
            (pins / name).symlink_to(REPO / 'pins' / name)
        volumes = self.output / 'volumes'
        volumes.mkdir(parents=True)
        for name in ('root.img', 'root.json', 'systemos.img', 'project.img', 'scratch-project.img', 'apple.trustcache'):
            (volumes / name).touch()
        raw, packed = volumes / 'data.img', volumes / 'scratch-data.img'
        with raw.open('wb') as stream:
            stream.truncate(1 << 20)
        packed.write_bytes(b'legacy')
        builds = []

        def make_data(command, **kwargs):
            self.assertEqual((command[1].name, command[2]), ('build_volumes.py', 'Data'))
            with raw.open('wb') as stream:
                stream.truncate(1 << 20)
            content = b'opt-in' if '--recipe' in command else b'default'
            builds.append(content)
            if builds == [b'default', b'opt-in']:
                # A failed build may leave both files present. A retry must replace them.
                packed.write_bytes(b'incomplete')
                raise subprocess.CalledProcessError(1, command)
            packed.write_bytes(content)

        with patch.dict(build.__globals__, REPO=fixture, prepare_guest=Mock()), \
                patch.object(subprocess, 'run', side_effect=make_data), redirect_stdout(io.StringIO()):
            build(self.output, self.work, None, 1)
            self.assertEqual(packed.read_bytes(), b'default')
            with self.assertRaises(subprocess.CalledProcessError):
                build(self.output, self.work, self.recipe, 1)
            build(self.output, self.work, self.recipe, 1)
            self.assertEqual(packed.read_bytes(), b'opt-in')
            build(self.output, self.work, self.recipe, 1)
            build(self.output, self.work, None, 1)
            self.assertEqual(packed.read_bytes(), b'default')
            self.assertEqual(builds, [b'default', b'opt-in', b'opt-in', b'default'])

    def test_data_boot_emits_only_the_requested_exec_deny_token(self):
        # Minimal inputs for the real packer, including a matching DTB pin and
        # trust-inventory identity. External build/download commands are intercepted.
        inputs = self.work / 'fixture-repo'
        pins = inputs / 'pins'
        pins.mkdir(parents=True)
        (pins / 'image-tools.lock.toml').symlink_to(REPO / 'pins/image-tools.lock.toml')
        (inputs / 'boards').symlink_to(REPO / 'boards', target_is_directory=True)
        dtb = b'fixture-dtb'
        (pins / 'firmware.lock.toml').write_text(
            '[erhai]\nramoops_base=0\nconsole_offset=0\nconsole_size=1\n'
            f'dtb_sha256="{hashlib.sha256(dtb).hexdigest()}"\n')
        vendor = self.output / 'boot-inputs/linux/usr/lib/erhai/boot/test/vendor_boot.img'
        vendor.parent.mkdir(parents=True)
        header = bytearray(4096)
        struct.pack_into('<8sII', header, 0, b'VNDRBOOT', 4, len(header))
        struct.pack_into('<II', header, 2096, 2128, len(dtb))
        vendor.write_bytes(header + dtb)

        volumes = self.output / 'desktop/volumes'
        volumes.mkdir(parents=True)
        root, data, trust = [volumes / name for name in ('root.img', 'scratch-data.img', 'graphics.trustcache')]
        root.touch()
        data.write_bytes(b'data')
        trust.touch()
        (volumes / 'inventory.json').write_text(json.dumps(
            {'root_stat': trust_gate.root_stat(root), 'seed_sha256': hashlib.sha256(data.read_bytes()).hexdigest()}))

        for options, wanted in (([], 'mobileactivationd,/usr/libexec/' + SERVICES),
                                (['--recipe', self.recipe], SERVICES)):
            with self.subTest(options=options):
                self.invoke('boot', '--data-seed', data, '--trust-cache', trust, *options,
                            REPO=inputs, checkout=Mock(), stage_file=Mock(), firmware=Mock())
                calls = [call.args for call in self.run.call_args_list if call.args[0] == 'docker']
                self.assertEqual(len(calls), 1)
                command = calls[0]
                tokens = command[command.index('--boot-args') + 1].split()
                self.assertEqual([t for t in tokens if t.startswith('k27-deny-exec=')], [DENY + wanted])
                self.run.reset_mock()


if __name__ == '__main__':
    unittest.main()
