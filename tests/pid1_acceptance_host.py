#!/usr/bin/env python3
"""Host-only parser/ownership/orchestration regression, never native qualification."""

import argparse
from contextlib import redirect_stderr, redirect_stdout
import importlib.util
import io
import json
import os
from pathlib import Path
import sys
import subprocess
import tempfile
import unittest
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'scripts'))
import pid1_evidence as evidence


def load(name, path):
    spec = importlib.util.spec_from_file_location(name, ROOT / path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


k6 = load('acceptance_native_test', 'scripts/core-k6.py')
acceptance = load('acceptance_entry_test', 'scripts/run-ubuntu-pid1-acceptance.py')


class AcceptanceContract(unittest.TestCase):
    def test_shared_parser_has_no_entrypoint_import(self):
        import k6_probes
        self.assertIs(acceptance.parse_status, evidence.parse_status)
        self.assertIs(k6.parse_status, evidence.parse_status)
        self.assertIs(k6_probes.parse_status, evidence.parse_status)
        self.assertEqual(k6_probes.PID1_NETWORK_PACKAGE_TIMEOUT_SECONDS, 1200)
        self.assertEqual(k6_probes.PID1_TWO_HOP_TIMEOUT_SECONDS, 1200)

    def test_package_assertions_and_missing_evidence(self):
        required = ('getent', 'resolvectl', 'dig', 'dns_udp_1_1_1_1', 'wget', 'curl_https',
                    'apt_update', 'apt_install_sl', 'dpkg_sl')
        with tempfile.TemporaryDirectory() as temporary:
            path = Path(temporary) / 'probe.log'
            self.assertEqual(evidence.parse_status(path), {})
            self.assertFalse(evidence.parse_network_package(path)['passed'])
            valid = '\n'.join(f'NETWORK_PACKAGE_STATUS {name} 0' for name in required)
            valid += '\nNETWORK_PACKAGE_REQUIRED_RESULT 0\n'
            path.write_text(valid)
            self.assertTrue(evidence.parse_network_package(path)['passed'])
            for name in required:
                path.write_text(valid.replace(f'NETWORK_PACKAGE_STATUS {name} 0', ''))
                self.assertFalse(evidence.parse_network_package(path)['passed'], name)
            path.write_text('A=0 B=124\nA=3\n')
            self.assertEqual(evidence.parse_status(path), {'A': '3', 'B': '124'})

    def test_r14_network_fixture_remains_a_strict_failure(self):
        fixture = ROOT / 'tests/fixtures/network-package-r14.log'
        parsed = evidence.parse_network_package(fixture)
        self.assertEqual(parsed['required_result'], 0)
        self.assertNotIn('wget', parsed['statuses'])
        self.assertFalse(parsed['passed'])

    def replay_r14_wget_status(self, status):
        transcript = (ROOT / 'tests/fixtures/network-package-r14.log').read_text()
        marker = 'NETWORK_PACKAGE_STATUS wget 0'
        collided = next(line for line in transcript.splitlines(keepends=True) if marker in line)
        prefix = collided.split(marker, 1)[0]
        self.assertTrue(prefix.strip().startswith('0K .'))
        script = (ROOT / 'scripts/probe-ubuntu-network-package.sh').read_text()
        function = script.split("remote_command='\n", 1)[1].split('\noverall=0', 1)[0]
        command = function + '\nrun wget sh -c \'printf "%s" "$PARTIAL_PREFIX"; exit "$PROBE_STATUS"\'\n'
        result = subprocess.run(['sh', '-c', command], capture_output=True, text=True,
                                env=dict(os.environ, PARTIAL_PREFIX=prefix, PROBE_STATUS=str(status)),
                                timeout=10)
        replay = transcript.replace(collided, result.stdout, 1)
        with tempfile.TemporaryDirectory() as temporary:
            path = Path(temporary) / 'network-package.log'
            path.write_text(replay)
            parsed = evidence.parse_network_package(path)
        return result, parsed

    def test_partial_network_output_status_is_own_line(self):
        result, parsed = self.replay_r14_wget_status(0)
        self.assertEqual(result.returncode, 0)
        self.assertIn('\nNETWORK_PACKAGE_STATUS wget 0\n', result.stdout)
        self.assertEqual(parsed['statuses'].get('wget'), 0)
        self.assertTrue(parsed['passed'])

    def test_partial_network_output_keeps_failure_status(self):
        result, parsed = self.replay_r14_wget_status(7)
        self.assertEqual(result.returncode, 7)
        self.assertIn('\nNETWORK_PACKAGE_STATUS wget 7\n', result.stdout)
        self.assertEqual(parsed['statuses'].get('wget'), 7)
        self.assertFalse(parsed['passed'])

    def test_acceptance_rejects_exploratory_and_single_run(self):
        for arguments in (['--slot', '1', '--runs', '1'], ['--slot', '1', '--no-probes'],
                          ['--slot', '1', '--exploratory-test-blob']):
            with redirect_stderr(io.StringIO()), self.assertRaises(SystemExit) as result:
                k6.main(arguments, acceptance=True)
            self.assertEqual(result.exception.code, 2)

    def drive(self, directory, codes=(0, 0), fingerprints=('same', 'same', 'same'), hashes=('blob', 'blob')):
        args = argparse.Namespace(run_id='host-test', host='host-unit-only', slot=1, tier='14', ncpus=4,
                                  blob=Path('unused-blob'), seed_local=None, runs=2,
                                  no_probes=False, exploratory_test_blob=False, output=directory / 'ledger.jsonl')
        with patch.object(k6, 'source_fingerprint', side_effect=fingerprints), \
                patch.object(k6, 'bank', side_effect=hashes), \
                patch.object(k6, 'plan', return_value=({}, [])), \
                patch.object(k6, 'execute', side_effect=codes) as execution, redirect_stdout(io.StringIO()):
            status = k6.run_consecutive(args)
        rows = [json.loads(line) for line in args.output.read_text().splitlines()]
        return status, rows[-1], execution.call_count

    def test_two_real_driver_outcomes_are_required(self):
        with tempfile.TemporaryDirectory() as temporary:
            status, result, count = self.drive(Path(temporary))
            self.assertEqual((status, count), (0, 2))
            self.assertTrue(result['passed'])
            self.assertEqual(result['exit_statuses'], [0, 0])
            self.assertEqual(result['ncpus'], 4)

    def test_failure_or_source_change_stops_consecutive_runs(self):
        for codes, fingerprints, hashes, count in (
                ((4,), ('same', 'same'), ('blob',), 1),
                ((0,), ('before', 'after'), ('blob',), 1),
                ((0,), ('same', 'same'), ('first', 'changed'), 1)):
            with tempfile.TemporaryDirectory() as temporary:
                status, result, called = self.drive(Path(temporary), codes, fingerprints, hashes)
                self.assertNotEqual(status, 0)
                self.assertFalse(result['passed'])
                self.assertEqual(called, count)


if __name__ == '__main__':
    unittest.main()
