#!/usr/bin/env python3
"""Unit tests of the admission scanner, not native K7 qualification evidence."""
import contextlib
import importlib.util
import io
import json
from pathlib import Path
import sys
import tempfile
import unittest
from unittest import mock

SPEC = importlib.util.spec_from_file_location('retirement_gate', Path(__file__).with_name('kmod_no_translator.py'))
gate = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(gate)


class AdmissionScannerTests(unittest.TestCase):
    def setUp(self):
        self.directory = tempfile.TemporaryDirectory(prefix='k7-gate-unit-')
        self.root = Path(self.directory.name)
        self.previous_root = gate.ROOT
        gate.ROOT = self.root

    def tearDown(self):
        gate.ROOT = self.previous_root
        self.directory.cleanup()

    def source(self, name, text):
        path = self.root / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(text)
        return path

    def test_discarded_frontends_and_missed_probe_paths(self):
        names = ('probes/projection_model_test.c', 'probes/stack_window_host.c',
                 'src/lkl/console_bridge.c', 'include/lkl_console_bridge.h',
                 'ps5/stages/runtime_stage.c', 'ps5/native/native-mn-proof.mk',
                 'ps5/build-mn.sh', 'scripts/shk-rename-sections.sh',
                 'tests/lkl_oom_ghost_host.py')
        for name in names:
            self.source(name, 'int main(void) { return 0; }\n')
        found = {str(path.relative_to(self.root)) for _, path in gate.discarded_paths()}
        self.assertEqual(found, set(names))

    def test_plain_english_translation_is_not_a_mechanism(self):
        for name in ('core/dev/dev_blk.c', 'core/net/net_sock.c',
                     'core/vec/vec_dispatch.c', 'fixtures/kmod_mm_revoke.c',
                     'kernel/mm/memory.c'):
            self.source(name, '/* Linux address translation; translator is historical prose. */\nint valid;\n')
        self.assertEqual(gate.symbol_violations([]), {})

    def test_exact_fibers_grants_and_park_are_found_in_every_root(self):
        sources = {
            'probes/fiber_probe.c': 'int lkl_kthread_fibers;\n',
            'core/sample.c': 'void (*fiber_dispatch)(void);\n',
            'kernel/mm/memory.c': 'int lkl_ext_user_reserve_foreign_arena(void);\n',
            'kmod/sample.c': 'int mode = GUEST_PROJECT_PARK;\n',
        }
        for name, text in sources.items():
            self.source(name, text)
        found = gate.symbol_violations([])
        self.assertEqual({name for _, name in found}, set(sources))

    def test_build_fragments_manifests_and_recursive_fetch_sync_are_scanned(self):
        sources = {
            'nested/Makefile': 'SOURCES = host/freebsd/worker.c\n',
            'core/build/inputs.mk': 'SOURCES = host/freebsd/translation_emit.c\n',
            'sources.lock.json': '{"directory":"vendor/zydis"}\n',
            'scripts/nested/source-fetch.py': 'decoder = "zydis"\n',
            'scripts/nested/sync.sh': 'cp host/freebsd/runner.c destination\n',
        }
        for name, text in sources.items():
            self.source(name, text)
        self.source('build/generated.mk', 'SOURCES = host/freebsd/runner.c\n')
        self.source('kmod/lkl_loader/test/build/stale.mk', 'SOURCES = host/freebsd/runner.c\n')
        self.assertEqual(set(gate.reference_violations([])), set(sources))

    def test_historical_prose_is_separate_but_executable_code_cannot_hide(self):
        self.source('docs/history/old.md', 'host/freebsd/runner.c is retired.\n')
        self.source('docs/history/hidden.py', 'print("old executable")\n')
        self.assertEqual(gate.reference_violations([]), {})
        self.assertEqual(gate.historical_executables(), ['docs/history/hidden.py'])

    def test_frozen_receipts_do_not_hide_executable_source_or_active_policy(self):
        self.source('ps5/live/evidence/old.json', '{"old":"lkl_ext_task_fibers"}\n')
        self.source('ps5/live/evidence/old.txt', 'Observed lkl_ext_task_fibers in the retired image.\n')
        self.source('ps5/live/evidence/moved.c', 'int lkl_ext_task_fibers;\n')
        self.source('ps5/console-safe.json', '{"active":"lkl_ext_task_fibers"}\n')
        executable = self.source('ps5/live/evidence/executable.json',
                                 '{"old":"lkl_ext_task_fibers"}\n')
        executable.chmod(0o755)
        found = {name for _, name in gate.symbol_violations([])}
        self.assertEqual(found, {'ps5/live/evidence/moved.c',
                                 'ps5/console-safe.json',
                                 'ps5/live/evidence/executable.json'})

    def test_inventory_can_never_be_a_qualified_receipt(self):
        output = self.root / 'inventory.json'
        with mock.patch.object(sys, 'argv', ['kmod_no_translator.py', '--no-build', str(output)]):
            with contextlib.redirect_stdout(io.StringIO()):
                status = gate.main()
        record = json.loads(output.read_text())
        self.assertEqual(status, 1)
        self.assertTrue(record['clean'])
        self.assertTrue(record['inventory_only'])
        self.assertFalse(record['qualified'])
        self.assertIsNone(record['build'])


if __name__ == '__main__':
    unittest.main()
