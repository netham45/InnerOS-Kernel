#!/usr/bin/env python3
"""The frozen host-suite runner builds K6 provenance from its own source."""

import hashlib
import json
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


class FrozenK6Provenance(unittest.TestCase):
    def setUp(self):
        self.directory = tempfile.TemporaryDirectory(prefix='lkl-suite-provenance-')
        self.addCleanup(self.directory.cleanup)
        self.source = Path(self.directory.name) / 'source'
        for relative in ('tests/run_core_host_suite.py',
                         'scripts/kvm-kmod/k6_benchmark.py',
                         'fixtures/ps5-syscall-bench/getppid_pct.c'):
            target = self.source / relative
            target.parent.mkdir(parents=True, exist_ok=True)
            shutil.copyfile(ROOT / relative, target)
        probe = self.source / 'scripts/kvm-kmod/check_benchmark.py'
        probe.write_text('''import hashlib, json, pathlib, sys
record = json.loads(pathlib.Path(sys.argv[sys.argv.index('--provenance') + 1]).read_text())
source = pathlib.Path(__file__).resolve().parents[2] / record['source']
binary = pathlib.Path(record['binary'])
assert record['passed'] and record['build']['exit_status'] == 0
assert hashlib.sha256(source.read_bytes()).hexdigest() == record['source_sha256']
assert hashlib.sha256(binary.read_bytes()).hexdigest() == record['binary_sha256']
print('source and real binary match provenance')
''')
        manifest = {'timeout_seconds': 60, 'scope': 'host-only detached-source test',
                    'tasks': [
                        {'name': 'test_k6_probes', 'command': [
                            '{python}', 'scripts/kvm-kmod/check_benchmark.py',
                            '--provenance', '{provenance}']},
                        {'name': 'other', 'command': ['{python}', '-c', 'print("other")']}]
                    }
        (self.source / 'tests/core_host_suite.json').write_text(json.dumps(manifest))

    def run_suite(self, name, *options):
        output = Path(self.directory.name) / name
        command = [sys.executable, str(self.source / 'tests/run_core_host_suite.py'),
                   '--output', str(output), *options]
        process = subprocess.run(command, cwd=self.source, capture_output=True, text=True)
        return output, process

    def test_default_builds_exact_detached_source_and_explicit_override_reuses_it(self):
        first, built = self.run_suite('default', '--only', 'test_k6_probes')
        self.assertEqual(built.returncode, 0, built.stderr + built.stdout)
        provenance = first / 'k6-benchmark/getppid-linux.provenance.json'
        record = json.loads(provenance.read_text())
        self.assertEqual(record['source_sha256'], hashlib.sha256(
            (self.source / record['source']).read_bytes()).hexdigest())
        self.assertEqual(record['binary_sha256'], hashlib.sha256(
            (first / 'k6-benchmark/getppid-linux').read_bytes()).hexdigest())
        self.assertEqual(record['build']['exit_status'], 0)
        self.assertEqual(json.loads((first / 'summary.json').read_text())['passed'], 1)
        self.assertIn('source and real binary match provenance',
                      (first / '001-test_k6_probes.stdout').read_text())

        second, reused = self.run_suite('explicit', '--only', 'test_k6_probes',
                                        '--provenance', str(provenance))
        self.assertEqual(reused.returncode, 0, reused.stderr + reused.stdout)
        self.assertEqual(json.loads((second / 'summary.json').read_text())['passed'], 1)
        self.assertFalse((second / 'k6-benchmark').exists())

    def test_unselected_k6_probe_does_not_compile(self):
        output, result = self.run_suite('other', '--only', 'other')
        self.assertEqual(result.returncode, 0, result.stderr + result.stdout)
        self.assertFalse((output / 'k6-benchmark').exists())
        self.assertEqual(json.loads((output / 'summary.json').read_text())['passed'], 1)

    def test_missing_snapshot_source_fails_closed(self):
        (self.source / 'fixtures/ps5-syscall-bench/getppid_pct.c').unlink()
        output, result = self.run_suite('missing-source', '--only', 'test_k6_probes')
        self.assertNotEqual(result.returncode, 0)
        self.assertIn('getppid_pct.c', result.stderr)
        self.assertFalse((output / 'summary.json').exists())


if __name__ == '__main__':
    unittest.main()
