#!/usr/bin/env python3
"""Host-only FreeBSD 11.0 tier selection and verified image-fetch regression."""
import contextlib
import hashlib
import importlib.util
import io
import json
import lzma
from pathlib import Path
import shlex
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[1]


def load(name, path):
    spec = importlib.util.spec_from_file_location(name, ROOT / path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


class Tier110Tests(unittest.TestCase):
    def test_all_native_drivers_accept_110_and_keep_old_tiers(self):
        for name in ('core-k0.py', 'core-k1.py', 'core-k2.py', 'core-k3.py',
                     'core-k4.py', 'core-k6.py'):
            with self.subTest(name=name):
                result = subprocess.run([sys.executable, str(ROOT / 'scripts' / name), '--help'],
                                        capture_output=True, text=True, timeout=20)
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertIn('11.0', result.stdout)
                self.assertIn('11d', result.stdout)
                self.assertIn('14d', result.stdout)
        for command in (('core-k5.py', 'network-package'), ('core-interactive.py', 'up')):
            result = subprocess.run([sys.executable, str(ROOT / 'scripts' / command[0]), command[1], '--help'],
                                    capture_output=True, text=True, timeout=20)
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertIn('11.0', result.stdout)
        for path, arguments in (('scripts/kvm-kmod.py', ['up', '--help']),
                                ('scripts/kvm-kmod/prepare.py', ['11.0', '--help']),
                                ('scripts/kvm-kmod/fetch.py', ['--help'])):
            result = subprocess.run([sys.executable, str(ROOT / path), *arguments],
                                    capture_output=True, text=True, timeout=20)
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertIn('11.0', result.stdout)

    def test_workstation_forwards_exact_110_tier_to_assigned_slot(self):
        harness = load('kvm_kmod_110', 'scripts/kvm-kmod.py')
        for tier in ('11.0', '11', '14'):
            with self.subTest(tier=tier):
                observed = []
                def fake_transport(command, slot, hop, **options):
                    request = json.loads(shlex.split(command[-1])[2])
                    observed.append((request, slot, hop))
                    return subprocess.CompletedProcess(command, 0, '{"exit_status":0}\n', '')
                with patch.object(harness, 'setup_step', side_effect=fake_transport), \
                     patch.object(sys, 'argv', ['kvm-kmod.py', 'up', '--slot', '3', '--tier', tier]), \
                     contextlib.redirect_stdout(io.StringIO()):
                    self.assertEqual(harness.main(), 0)
                self.assertEqual(len(observed), 1)
                request, slot, hop = observed[0]
                self.assertEqual((request['action'], request['slot'], request['tier'], slot, hop),
                                 ('up', 3, tier, 3, 'workstation-to-kvmhost'))

    def test_official_manifest_verification_and_corrupt_image_rejection(self):
        fetch = load('kvm_fetch_110', 'scripts/kvm-kmod/fetch.py')
        image = b'official-freebsd-11.0-qcow2'
        source = b'official-freebsd-11.0-src.txz'
        compressed = lzma.compress(image)
        image_sha = hashlib.sha256(compressed).hexdigest()
        source_sha = hashlib.sha256(source).hexdigest()
        checksums = ('SHA256 (FreeBSD-11.0-RELEASE-amd64.qcow2.xz) = ' + image_sha + '\n').encode()
        manifest = ('src.txz\t' + source_sha + '\t0\tsrc\t"Source tree"\toff\n').encode()
        def urlopen(url, timeout=120):
            contents = checksums if url.endswith('CHECKSUM.SHA256') else manifest
            self.assertTrue(url.endswith(('CHECKSUM.SHA256', 'MANIFEST')), url)
            return io.BytesIO(contents)
        with tempfile.TemporaryDirectory() as tmp:
            with patch.object(fetch, 'DIRECTORY', Path(tmp)), \
                 patch.object(fetch.urllib.request, 'urlopen', side_effect=urlopen), \
                 patch.object(sys, 'argv', ['fetch.py', '--tier', '11.0']):
                def download(url, target):
                    self.assertIn('11.0-RELEASE', url)
                    target.write_bytes(compressed if url.endswith('.qcow2.xz') else source if url.endswith('src.txz') else manifest)
                with patch.object(fetch, 'download', side_effect=download), \
                     contextlib.redirect_stdout(io.StringIO()):
                    fetch.main()
                record = json.loads((Path(tmp) / 'SHA256.json').read_text())
                self.assertEqual(set(record), {'11.0'})
                self.assertEqual(record['11.0']['sha256'], image_sha)
                self.assertEqual(record['11.0']['src_sha256'], source_sha)
                self.assertEqual((Path(tmp) / 'official-11.0.qcow2').read_bytes(), image)
                (Path(tmp) / 'FreeBSD-11.0-RELEASE-amd64.qcow2.xz').write_bytes(b'corrupt')
                with self.assertRaisesRegex(RuntimeError, 'image checksum mismatch'):
                    fetch.main()


if __name__ == '__main__':
    unittest.main()
