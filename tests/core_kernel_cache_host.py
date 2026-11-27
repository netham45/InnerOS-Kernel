#!/usr/bin/env python3
"""Host unit tests of the real cache/locks with synthetic kernel build outputs.

These test content addressing and orchestration, not an LKL compilation or VM.
"""
import json
import multiprocessing
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'core/build'))
from kernel_cache import KernelCache, content_key, identity


def outputs(entry, value=b'unit lkl object'):
    obj = entry / 'kernel'
    obj.mkdir()
    (obj / 'lkl.o').write_bytes(value)
    (obj / '.config').write_text('CONFIG_LKL_HOST_FREEBSD_KERNEL=y\n')
    (obj / '.lkl-kcflags').write_text('-DUNIT=1')
    (obj / 'modules.builtin').write_bytes(b'kernel/fs/overlayfs/overlay.ko\n')
    (obj / 'modules.builtin.bin').write_bytes(b'unit builtin index')
    (obj / 'modules_builtin.h').write_text('/* unit builtin header */\n')


def slow_builder(root, destination, inputs, building, release, messages):
    cache = KernelCache(root, 1024 ** 2)

    def build(entry):
        source = entry / 'kernel-src'
        source.mkdir()
        (source / 'first-half').write_bytes(b'a' * 4096)
        building.set()
        if not release.wait(30):
            raise RuntimeError('test never released the builder')
        (source / 'second-half').write_bytes(b'b' * 4096)
        outputs(entry, b'slow build')

    messages.put(cache.use(inputs, destination, build))


def prune_cli(root, max_gb):
    result = subprocess.run([sys.executable, str(ROOT / 'core/build/kernel_cache.py'), 'prune',
                             '--root', str(root), '--max-gb', str(max_gb)],
                            capture_output=True, text=True, check=True)
    return json.loads(result.stdout)


def competing_user(root, destination, inputs, started, acquired, messages):
    cache = KernelCache(root, 1024 ** 2)
    started.set()
    with cache.locked(content_key(inputs)):
        acquired.set()
    result = cache.use(inputs, destination, lambda entry: outputs(entry))
    messages.put(result)


class KernelCacheTests(unittest.TestCase):
    def setUp(self):
        self.temporary = tempfile.TemporaryDirectory()
        self.addCleanup(self.temporary.cleanup)
        self.root = Path(self.temporary.name)
        self.cache = KernelCache(self.root / 'cache', 1024 ** 2)
        self.inputs = dict(format='unit', source='same bytes', kcflags='-DUNIT=1')

    def test_same_key_builds_once_and_exports_independent_outputs(self):
        built = []
        def build(entry):
            built.append(entry)
            outputs(entry)
        first = self.cache.use(self.inputs, self.root / 'first', build)
        second = self.cache.use(self.inputs, self.root / 'second', build)
        self.assertFalse(first['hit'])
        self.assertTrue(second['hit'])
        self.assertEqual(first['key'], second['key'])
        self.assertEqual(len(built), 1)
        self.assertEqual(len(list(self.cache.entries.iterdir())), 1)
        self.assertEqual((self.root / 'second/kernel/.lkl-cache-key').read_text().strip(), first['key'])
        (self.root / 'first/kernel/lkl.o').write_bytes(b'local corruption')
        self.assertEqual((built[0] / 'kernel/lkl.o').read_bytes(), b'unit lkl object')
        self.assertEqual((self.root / 'second/kernel/lkl.o').read_bytes(), b'unit lkl object')
        self.assertEqual((self.root / 'second/kernel/modules.builtin.bin').read_bytes(),
                         b'unit builtin index')

    def test_overlay_config_codegen_and_toolchain_change_key_not_root_or_jobs(self):
        source = self.root / 'source'
        (source / 'kernel').mkdir(parents=True)
        (source / 'config').mkdir()
        (source / 'kernel/.upstream').write_text('pinned')
        (source / 'kernel/.delete').write_text('old/file\n')
        overlay = source / 'kernel/flags.c'
        overlay.write_text('original')
        fragment = source / 'config/lkl-systemd.config'
        fragment.write_text('CONFIG_EXT4_FS=y\n')
        policy = source / 'config/required-kernel-options.txt'
        policy.write_text('CONFIG_EXT4_FS\n')
        def record(**overrides):
            values = dict(upstream_commit='a' * 40, base_config=b'baseline', host_mode='kernel',
                          kcflags='', toolchain={'cc': 'version1', 'container_image_id': 'image1'}, environment={})
            values.update(overrides)
            return identity(source, **values)
        before = content_key(record())
        overlay.write_text('changed')
        self.assertNotEqual(before, content_key(record()))
        overlay.write_text('original')
        for change in (dict(upstream_commit='b' * 40), dict(base_config=b'other'),
                       dict(host_mode='userspace'), dict(kcflags='-DOTHER=1'),
                       dict(toolchain={'cc': 'version2'}), dict(environment={'KBUILD_BUILD_USER': 'other'})):
            with self.subTest(change=change):
                self.assertNotEqual(before, content_key(record(**change)))
        fragment.write_text('CONFIG_EXT4_FS=n\n')
        self.assertNotEqual(before, content_key(record()))
        fragment.write_text('CONFIG_EXT4_FS=y\n')
        policy.write_text('CONFIG_EXT4_FS\nCONFIG_LSM="apparmor"\n')
        self.assertNotEqual(before, content_key(record()))
        policy.write_text('CONFIG_EXT4_FS\n')
        self.assertEqual(before, content_key(record()))
        self.assertNotIn('jobs', record())
        self.assertNotIn('root', record())

    def test_concurrent_build_waits_on_actual_process_lock_then_reuses(self):
        context = multiprocessing.get_context('spawn')
        started, acquired, messages = context.Event(), context.Event(), context.Queue()
        process = context.Process(target=competing_user,
                                  args=(self.cache.root, self.root / 'other', self.inputs, started, acquired, messages))
        key = content_key(self.inputs)
        with self.cache.locked(key) as entry:
            entry.mkdir()
            process.start()
            self.assertTrue(started.wait(10), 'child never attempted cache admission')
            self.assertFalse(acquired.wait(0.2), 'child entered while parent held the key lock')
            outputs(entry)
            self.cache.complete(entry, self.inputs)
        self.assertTrue(acquired.wait(10), 'child did not enter after lock release')
        process.join(10)
        if process.is_alive():
            process.kill()
            process.join()
            self.fail('concurrent cache test timed out')
        self.assertEqual(process.exitcode, 0)
        result = messages.get(timeout=2)
        self.assertTrue(result['hit'])
        self.assertEqual(len(list(self.cache.entries.iterdir())), 1)

    def test_corrupt_and_incomplete_entries_are_not_hits(self):
        first = self.cache.use(self.inputs, self.root / 'first', lambda entry: outputs(entry))
        entry = self.cache.entry(first['key'])
        (entry / 'kernel/lkl.o').write_bytes(b'corrupt cached object')
        result = self.cache.use(self.inputs, self.root / 'second', lambda entry: outputs(entry, b'rebuilt'))
        self.assertFalse(result['hit'])
        self.assertEqual((self.root / 'second/kernel/lkl.o').read_bytes(), b'rebuilt')
        (entry / 'kernel/modules.builtin.bin').write_bytes(b'corrupt module index')
        result = self.cache.use(self.inputs, self.root / 'metadata', lambda item: outputs(item))
        self.assertFalse(result['hit'])
        self.assertEqual((self.root / 'metadata/kernel/modules.builtin.bin').read_bytes(),
                         b'unit builtin index')
        (entry / 'complete.json').unlink()
        self.assertFalse(self.cache.use(self.inputs, self.root / 'third', lambda path: outputs(path))['hit'])

    def test_export_survives_lru_eviction_and_oldest_entry_is_removed(self):
        first = self.cache.use(self.inputs, self.root / 'first', lambda entry: outputs(entry))
        other = dict(self.inputs, source='different')
        second = self.cache.use(other, self.root / 'second', lambda entry: outputs(entry, b'second'))
        old, recent = self.cache.entry(first['key']), self.cache.entry(second['key'])
        os.utime(old, ns=(100, 100))
        os.utime(recent, ns=(200, 200))
        self.cache.max_bytes = json.loads((recent / 'complete.json').read_text())['allocated_bytes']
        self.assertEqual(self.cache.prune(), [first['key']])
        self.assertFalse(old.exists())
        self.assertTrue(recent.exists())
        self.assertEqual((self.root / 'first/kernel/lkl.o').read_bytes(), b'unit lkl object')

    def test_prune_does_not_remove_a_locked_entry(self):
        first = self.cache.use(self.inputs, self.root / 'first', lambda entry: outputs(entry))
        self.cache.max_bytes = 1
        with self.cache.locked(first['key']):
            self.assertEqual(self.cache.prune(), [])
            self.assertTrue(self.cache.entry(first['key']).exists())
        self.assertEqual(self.cache.prune(), [first['key']])
        self.assertEqual((self.root / 'first/kernel/lkl.o').read_bytes(), b'unit lkl object')

    def test_eviction_never_removes_an_entry_a_process_is_building(self):
        context = multiprocessing.get_context('spawn')
        building, release, messages = context.Event(), context.Event(), context.Queue()
        process = context.Process(target=slow_builder,
                                  args=(self.cache.root, self.root / 'built', self.inputs, building, release, messages))
        process.start()
        try:
            self.assertTrue(building.wait(20), 'builder never entered its entry')
            entry = self.cache.entry(content_key(self.inputs))
            # Every eviction route, in-process and the CLI an outside cleaner must use, at a zero budget.
            self.assertEqual(self.cache.prune(0), [])
            self.assertEqual(prune_cli(self.cache.root, 0)['evicted'], [])
            self.assertEqual((entry / 'kernel-src/first-half').read_bytes(), b'a' * 4096)
            release.set()
            result = messages.get(timeout=20)
            process.join(20)
            self.assertEqual(process.exitcode, 0)
        finally:
            release.set()
            if process.is_alive():
                process.kill()
                process.join()
        self.assertFalse(result['hit'])
        self.assertEqual((entry / 'kernel-src/second-half').read_bytes(), b'b' * 4096)
        self.assertEqual((self.root / 'built/kernel/lkl.o').read_bytes(), b'slow build')
        self.assertEqual(prune_cli(self.cache.root, 0)['evicted'], [result['key']])
        self.assertFalse(entry.exists())
        self.assertEqual(list(self.cache.trash.iterdir()), [])

    def test_user_after_eviction_rebuilds_a_whole_entry_and_stale_trash_is_collected(self):
        first = self.cache.use(self.inputs, self.root / 'first', lambda entry: outputs(entry))
        (self.cache.trash / 'crashed-pruner').mkdir()
        (self.cache.trash / 'crashed-pruner/leftover').write_bytes(b'x')
        self.assertEqual(self.cache.prune(0), [first['key']])
        self.assertEqual(list(self.cache.trash.iterdir()), [])
        again = self.cache.use(self.inputs, self.root / 'second', lambda entry: outputs(entry, b'rebuilt'))
        self.assertFalse(again['hit'])
        self.assertTrue(self.cache.valid(self.cache.entry(first['key']), self.inputs))
        self.assertEqual((self.root / 'second/kernel/lkl.o').read_bytes(), b'rebuilt')


if __name__ == '__main__':
    unittest.main()
