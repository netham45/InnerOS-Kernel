#!/usr/bin/env python3
"""Host unit regressions for build-input stability, not blob/VM qualification.

Git responses are fixture data (no commits or worktree changes); the production
identity/comparison/metadata functions hash actual temporary source files.
"""
import copy
import json
import os
from pathlib import Path
import sys
import tempfile
import unittest
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'core/build'))
import provenance


class ProvenanceTests(unittest.TestCase):
    def setUp(self):
        self.directory = tempfile.TemporaryDirectory()
        self.addCleanup(self.directory.cleanup)
        self.root = Path(self.directory.name)
        self.head = '1' * 40
        self.diff = b''
        self.tracked = {'core/entry.c', 'kernel/.upstream', 'kernel/.delete',
                        'kmod/adapter.c', 'tools/lklctl/main.c', 'include/api.h',
                        'config/lkl.config', 'Makefile'}
        self.untracked = set()
        for name in self.tracked:
            self.put(name, 'original ' + name + '\n')
        self.tracked.add('tools/lklctl/Makefile')
        self.put('tools/lklctl/Makefile', 'SOURCES = main.c\nCPPFLAGS += -I../../include\n')
        self.put('tools/lklctl/main.c', 'int main(void) { return 0; }\n')
        self.addCleanup(patch.stopall)
        patch.object(provenance, 'ROOT', self.root).start()
        patch.object(provenance.subprocess, 'check_output', side_effect=self.command).start()

    def put(self, name, text):
        path = self.root / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(text)
        return path

    def command(self, arguments, **kwargs):
        if arguments[0] != 'git':
            return 'unit toolchain 1\n' if kwargs.get('text') else b'unit toolchain 1\n'
        args = arguments[3:]
        if args == ['rev-parse', 'HEAD']:
            return (self.head + '\n').encode()
        if args[0] == 'diff':
            # The recorded reference must be the captured HEAD, not a later HEAD.
            self.assertEqual(args[4], self.head)
            self.assertIn('--', args)
            self.assertNotIn('docs', args)
            self.assertNotIn('artifacts', args)
            self.assertIn('kmod', args)
            self.assertIn('tools/lklctl', args)
            return self.diff
        self.assertEqual(args[0], 'ls-files')
        scopes = args[args.index('--') + 1:]
        self.assertEqual(tuple(scopes), provenance.build_input_scopes(self.root))
        names = self.tracked | self.untracked if '--cached' in args else self.untracked
        selected = sorted(name for name in names if any(name == scope or name.startswith(scope + '/') for scope in scopes))
        return b''.join(os.fsencode(name) + b'\0' for name in selected)

    def identity(self):
        return provenance.source_identity()

    def test_head_documentation_evidence_and_other_tools_do_not_invalidate(self):
        before = self.identity()
        self.head = '2' * 40
        for name in ('docs/plan.md', 'artifacts/run.json', 'tests/new_test.py', 'tools/other/probe.c'):
            self.put(name, 'concurrent non-build edit\n')
            self.untracked.add(name)
        after = self.identity()
        self.assertNotEqual(before['git_head'], after['git_head'])
        self.assertEqual(before['build_inputs_sha256'], after['build_inputs_sha256'])
        self.assertTrue(provenance.same_build_inputs(before, after))
        self.assertFalse(any(name.startswith(('docs/', 'artifacts/', 'tests/', 'tools/other/'))
                             for name in after['build_inputs_files']))

    def test_each_input_scope_invalidates_on_content_change(self):
        before = self.identity()
        for name in sorted(self.tracked):
            with self.subTest(name=name):
                original = (self.root / name).read_text()
                self.put(name, original + 'changed\n')
                self.assertFalse(provenance.same_build_inputs(before, self.identity()))
                self.put(name, original)

    def test_new_deleted_and_executable_inputs_invalidate(self):
        before = self.identity()
        added = self.put('core/new.c', 'new source\n')
        self.untracked.add('core/new.c')
        self.assertFalse(provenance.same_build_inputs(before, self.identity()))
        self.untracked.clear()
        added.unlink()
        self.assertTrue(provenance.same_build_inputs(before, self.identity()))
        path = self.root / 'core/entry.c'
        path.chmod(0o755)
        self.assertFalse(provenance.same_build_inputs(before, self.identity()))
        path.chmod(0o644)
        path.unlink()
        self.assertFalse(provenance.same_build_inputs(before, self.identity()))

    def test_uncompiled_backups_and_python_bytecode_are_explicitly_excluded(self):
        before = self.identity()
        for name in ('core/entry.c.orig', 'core/entry.c.rej', 'core/build/__pycache__/x.pyc'):
            self.put(name, 'not a compiled input\n')
            self.untracked.add(name)
        after = self.identity()
        self.assertTrue(provenance.same_build_inputs(before, after))
        self.assertIn('**/*.orig', after['build_inputs_excludes'])

    def test_symlink_referent_changes_invalidate_even_when_link_is_unchanged(self):
        target = self.put('external.h', 'one\n')
        (self.root / 'include/link.h').symlink_to(target)
        self.untracked.add('include/link.h')
        before = self.identity()
        target.write_text('two\n')
        self.assertFalse(provenance.same_build_inputs(before, self.identity()))

    def test_committing_identical_inputs_does_not_invalidate(self):
        self.diff = b'pending code diff'
        before = self.identity()
        self.head = '3' * 40
        self.diff = b''
        after = self.identity()
        self.assertNotEqual(before['dirty_sha256'], after['dirty_sha256'])
        self.assertTrue(provenance.same_build_inputs(before, after))

    def test_metadata_preserves_captured_head_but_accepts_noninput_churn(self):
        source = self.identity()
        captured = self.put('capture.json', json.dumps(source))
        config = self.put('lkl.config', 'CONFIG_LKL=y\n')
        self.put('.lkl-kcflags', '')
        flags = self.put('flags', 'unit-cc -fPIC\n')
        self.head = '4' * 40
        with patch.dict(os.environ, CORE_BUILD_IMAGE_ID='unit-image'):
            result = provenance.metadata(captured, config, flags, 'unit-cc', 'unit-ld', 'unit-objcopy', 1)
            self.assertEqual(result['source'], source)
            self.put('core/entry.c', 'actual concurrent code change\n')
            with self.assertRaisesRegex(ValueError, 'build inputs changed'):
                provenance.metadata(captured, config, flags, 'unit-cc', 'unit-ld', 'unit-objcopy', 1)

    def test_computed_native_sources_headers_and_ignored_assets_invalidate(self):
        self.put('tools/lklctl/Makefile',
                 'SOURCES = main.c ../../host/freebsd/native.c\n'
                 'HEADERS = ../../src/lkl/native.h\n'
                 'ASSETS = ../../vendor/xterm/asset.js\n'
                 'INCLUDES = -I../../src/lkl\nCPPFLAGS += $(INCLUDES)\n')
        self.put('host/freebsd/native.c', '#include "native.h"\n')
        self.put('src/lkl/native.h', '#define NATIVE 1\n')
        self.put('vendor/xterm/asset.js', 'var asset = 1;\n')
        self.tracked.update(('host/freebsd/native.c', 'src/lkl/native.h'))
        before = self.identity()
        for name in ('host/freebsd/native.c', 'src/lkl/native.h', 'vendor/xterm/asset.js'):
            with self.subTest(name=name):
                self.assertIn(name, before['build_inputs_files'])
                original = (self.root / name).read_text()
                self.put(name, original + '/* changed */\n')
                self.assertFalse(provenance.same_build_inputs(before, self.identity()))
                self.put(name, original)
        self.tracked.add('host/freebsd/uncompiled.c')
        self.put('host/freebsd/uncompiled.c', 'not a build input\n')
        self.assertTrue(provenance.same_build_inputs(before, self.identity()))

    def test_legacy_records_keep_their_strict_comparison(self):
        legacy = dict(git_head='old', dirty_sha256='old')
        self.assertTrue(provenance.same_build_inputs(legacy, copy.deepcopy(legacy)))
        self.assertFalse(provenance.same_build_inputs(legacy, dict(legacy, git_head='new')))
        self.assertFalse(provenance.same_build_inputs(legacy, self.identity()))


if __name__ == '__main__':
    unittest.main()
