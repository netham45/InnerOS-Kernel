#!/usr/bin/env python3
"""Host-only publication guards; no kernel or VM is started."""
import hashlib
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'core/build'))
from publication import MARKER, build_lock, check_open, seal, validate_version


class PublicationTests(unittest.TestCase):
    def image(self, directory):
        directory.mkdir()
        (directory / 'bundle').mkdir()
        manifest = {}
        for name, key, data in (('lkl-core.bin', 'blob_sha256', b'unit image'),
                                ('lkl-core.elf', 'elf_sha256', b'unit ELF')):
            (directory / name).write_bytes(data)
            manifest[key] = hashlib.sha256(data).hexdigest()
        (directory / 'bundle/manifest.json').write_text(json.dumps(manifest))

    def test_version_names_and_paths(self):
        for version in ('', '../v11', 'v/11', 'x' * 65):
            with self.assertRaises(ValueError):
                validate_version(version)
        validate_version('v11')
        check_open(Path('/unused/core-v11'), 'v11')
        check_open(Path('/unused/core-v11-test'), 'v11')
        with self.assertRaises(ValueError):
            check_open(Path('/unused/core'), 'v11')

    def test_seal_is_write_once_and_guards_unversioned_callers(self):
        with tempfile.TemporaryDirectory() as temporary:
            directory = Path(temporary) / 'core-v11'
            self.image(directory)
            seal(directory, 'v11')
            before = {path.name: path.read_bytes() for path in directory.iterdir() if path.is_file()}
            for action in (lambda: check_open(directory), lambda: check_open(directory, 'v11'),
                           lambda: seal(directory, 'v11')):
                with self.assertRaises(ValueError):
                    action()
            self.assertEqual(before, {path.name: path.read_bytes() for path in directory.iterdir() if path.is_file()})

    def test_incomplete_version_and_bad_hash_cannot_publish(self):
        with tempfile.TemporaryDirectory() as temporary:
            directory = Path(temporary) / 'core-v11'
            self.image(directory)
            with self.assertRaises(ValueError):
                check_open(directory, 'v11')
            (directory / 'lkl-core.bin').write_bytes(b'changed')
            with self.assertRaises(ValueError):
                seal(directory, 'v11')
            self.assertFalse((directory / MARKER).exists())

    def test_version_build_lock_rejects_second_writer(self):
        with tempfile.TemporaryDirectory() as temporary:
            directory = Path(temporary) / 'core-v11'
            with build_lock(directory, 'v11'):
                with self.assertRaises(BlockingIOError):
                    with build_lock(directory, 'v11'):
                        self.fail('concurrent writer entered')

    def test_make_guard_runs_before_metadata_or_linker(self):
        with tempfile.TemporaryDirectory() as temporary:
            directory = Path(temporary) / 'core-v11'
            self.image(directory)
            seal(directory, 'v11')
            before = {path: path.read_bytes() for path in directory.rglob('*') if path.is_file()}
            result = subprocess.run(['make', '--no-print-directory', 'core-blob-native',
                                     'CORE_BUILD=' + str(directory),
                                     'CORE_KERNEL_BUILD=' + str(directory / 'kernel-build')],
                                    cwd=ROOT, capture_output=True, text=True)
            self.assertNotEqual(result.returncode, 0)
            self.assertIn('published and immutable', result.stdout + result.stderr)
            self.assertEqual(before, {path: path.read_bytes() for path in directory.rglob('*') if path.is_file()})

    def test_versioned_make_layout(self):
        target = 'publication-layout:;@printf "%s\\n" "$(CORE_BUILD)" "$(CORE_KERNEL_BUILD)"'
        for test, expected in (('0', 'core-v11'), ('1', 'core-v11-test')):
            result = subprocess.run(['make', '-s', '-f', 'core/build/core.mk', '--eval', target,
                                     'publication-layout', 'CORE_VERSION=v11', 'LKL_CORE_TEST=' + test],
                                    cwd=ROOT, capture_output=True, text=True, check=True)
            self.assertEqual(result.stdout.splitlines(), ['build/' + expected, 'build/core-kernel-v11'])


if __name__ == '__main__':
    unittest.main()
