#!/usr/bin/env python3
"""Real Git-index archive and detached native-header provenance tests."""

import importlib.util
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
HELPER = ROOT / 'scripts/freeze-staged-source.py'
SPEC = importlib.util.spec_from_file_location('bsd_iface_extract', ROOT / 'tools/bsd_iface_extract.py')
EXTRACT = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(EXTRACT)


class FrozenStagedSource(unittest.TestCase):
    def setUp(self):
        self.directory = tempfile.TemporaryDirectory(prefix='lkl-frozen-index-')
        self.addCleanup(self.directory.cleanup)
        base = Path(self.directory.name)
        self.repo = base / 'workspace/source'
        self.repo.mkdir(parents=True)
        self.external = base / 'workspace/native/sys/param.h'
        self.external.parent.mkdir(parents=True)
        self.external.write_text('#define NATIVE 1\n')
        self.source = self.repo / 'source/example.c'
        self.source.parent.mkdir(parents=True)
        self.source.write_text('int version = 0;\n')
        # A minimal real builder tree: the frozen core/build modules compute the marker.
        for module in sorted((ROOT / 'core/build').glob('*.py')):
            target = self.repo / 'core/build' / module.name
            target.parent.mkdir(parents=True, exist_ok=True)
            target.write_bytes(module.read_bytes())
        self.scoped = self.repo / 'core/probe.c'
        self.scoped.write_text('int probe = 0;\n')
        for name, text in (('tools/lklctl/Makefile', 'SOURCES = main.c\nall: cli\ncli: $(SOURCES)\n'),
                           ('tools/lklctl/main.c', 'int main(void) { return 0; }\n'),
                           ('kernel/.upstream', '0123456789abcdef\n'), ('kernel/.delete', 'none\n'),
                           ('Makefile', 'all:\n'), ('sources.lock.json', '{}\n')):
            (self.repo / name).parent.mkdir(parents=True, exist_ok=True)
            (self.repo / name).write_text(text)
        subprocess.run(['git', 'init', '-q', str(self.repo)], check=True)
        subprocess.run(['git', '-C', str(self.repo), 'add', '-A'], check=True)
        subprocess.run(['git', '-C', str(self.repo), '-c', 'user.name=Frozen Archive Test',
                        '-c', 'user.email=freeze@example.invalid', 'commit', '-q',
                        '-m', 'baseline'], check=True)
        self.source.write_text('int version = 1;\n')
        self.scoped.write_text('int probe = 1;\n')
        subprocess.run(['git', '-C', str(self.repo), 'add', 'source/example.c', 'core/probe.c'], check=True)
        self.first = base / 'build/first/source'
        self.second = base / 'build/second/source'

    def run_helper(self, output, repo=None, env=None):
        return subprocess.run([sys.executable, str(HELPER), '--repo', str(repo or self.repo),
                               '--output', str(output)], capture_output=True, text=True, env=env)

    def test_only_index_bytes_are_frozen_and_external_paths_stay_canonical(self):
        self.source.write_text('int version = 2;\n')  # Worktree change must stay out.
        result = self.run_helper(self.first)
        self.assertEqual(result.returncode, 0, result.stderr)
        marker = json.loads((self.first / '.private-source.json').read_text())
        self.assertEqual(json.loads(result.stdout), marker)
        self.assertEqual(marker['original_root'], str(self.repo))
        self.assertEqual(marker['staged_tree'], subprocess.check_output(
            ['git', '-C', str(self.repo), 'write-tree'], text=True).strip())
        self.assertEqual(marker['archive_exit_status'], 0)
        self.assertEqual(marker['extract_exit_status'], 0)
        self.assertEqual((self.first / 'source/example.c').read_text(), 'int version = 1;\n')
        self.assertEqual(self.source.read_text(), 'int version = 2;\n')
        self.assertEqual(EXTRACT.Source(self.external, self.first).relative,
                         '../native/sys/param.h')
        unmarked = self.first.parent.parent / 'unmarked/source'
        unmarked.mkdir(parents=True)
        with self.assertRaisesRegex(ValueError, 'external native headers require'):
            EXTRACT.Source(self.external, unmarked)

    def test_marker_carries_builder_fields_and_provenance_accepts_it(self):
        result = self.run_helper(self.first)
        self.assertEqual(result.returncode, 0, result.stderr)
        marker = json.loads((self.first / '.private-source.json').read_text())
        self.assertEqual(marker['object_format'], 'sha1')
        self.assertEqual(marker['git_head'], subprocess.check_output(
            ['git', '-C', str(self.repo), 'rev-parse', 'HEAD'], text=True).strip())
        self.assertIn('core', marker['scopes'])
        self.assertIn('tools', marker['scopes'])
        self.assertEqual([(row['path'], row['change']) for row in marker['changes']],
                         [('core/probe.c', 'modified')])
        capture = self.first.parent / 'identity.json'
        built = subprocess.run([sys.executable, str(self.first / 'core/build/provenance.py'),
                                '--capture', str(capture)], capture_output=True, text=True)
        self.assertEqual(built.returncode, 0, built.stderr)
        identity = json.loads(capture.read_text())
        self.assertEqual(identity['snapshot_sha256'], marker['snapshot_sha256'])
        self.assertEqual(identity['snapshot_scopes'], marker['scopes'])
        self.assertEqual(identity['changes_from_head'], marker['changes'])
        self.assertTrue(identity['dirty'])
        self.assertIn('core/probe.c', identity['build_inputs_files'])

    def test_existing_archive_is_never_overwritten(self):
        self.assertEqual(self.run_helper(self.first).returncode, 0)
        marker = (self.first / '.private-source.json').read_bytes()
        self.source.write_text('int version = 2;\n')
        subprocess.run(['git', '-C', str(self.repo), 'add', 'source/example.c'], check=True)
        refused = self.run_helper(self.first)
        self.assertNotEqual(refused.returncode, 0)
        self.assertIn('refusing to overwrite frozen source', refused.stderr)
        self.assertEqual((self.first / 'source/example.c').read_text(), 'int version = 1;\n')
        self.assertEqual((self.first / '.private-source.json').read_bytes(), marker)
        next_tree = self.run_helper(self.second)
        self.assertEqual(next_tree.returncode, 0, next_tree.stderr)
        self.assertEqual((self.second / 'source/example.c').read_text(), 'int version = 2;\n')
        self.assertNotEqual(json.loads(next_tree.stdout)['staged_tree'], json.loads(marker)['staged_tree'])

    def test_explicit_private_index_keeps_shared_index_out(self):
        private_index = self.first.parent.parent / 'private-index'
        private_index.parent.mkdir(parents=True)
        env = dict(os.environ, GIT_INDEX_FILE=str(private_index))
        subprocess.run(['git', '-C', str(self.repo), 'read-tree', 'HEAD'],
                       check=True, env=env)
        self.source.write_text('int version = 2;\n')
        subprocess.run(['git', '-C', str(self.repo), 'add', 'source/example.c'],
                       check=True, env=env)
        result = self.run_helper(self.first, env=env)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual((self.first / 'source/example.c').read_text(), 'int version = 2;\n')
        shared = subprocess.run(['git', '-C', str(self.repo), 'show', ':source/example.c'],
                                check=True, capture_output=True, text=True)
        self.assertEqual(shared.stdout, 'int version = 1;\n')
        self.assertEqual(json.loads(result.stdout)['staged_tree'],
                         subprocess.check_output(['git', '-C', str(self.repo), 'write-tree'],
                                                 text=True, env=env).strip())

    def test_subdirectory_is_not_mistaken_for_worktree_root(self):
        wrong = self.run_helper(self.first, self.repo / 'source')
        self.assertNotEqual(wrong.returncode, 0)
        self.assertIn('--repo must be the Git worktree root', wrong.stderr)
        self.assertFalse(self.first.exists())


if __name__ == '__main__':
    unittest.main()
