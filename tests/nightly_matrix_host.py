#!/usr/bin/env python3
"""Host-only native nightly aggregation/fingerprint unit tests; no VM receipt."""

import argparse
from contextlib import redirect_stdout, redirect_stderr
from copy import deepcopy
import importlib.util
import io
import json
from pathlib import Path
import sys
import tempfile
import unittest
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[1]
spec = importlib.util.spec_from_file_location('native_nightly_test', ROOT / 'scripts/run-nightly-matrix.py')
nightly = importlib.util.module_from_spec(spec)
spec.loader.exec_module(nightly)
from pid1_evidence import source_fingerprint


def matrix_record(full=False, include_k6=False):
    """The default record is the release smoke (one production row per tier); full=True is the per-gate matrix, include_k6 adds its K6 rows."""
    components = nightly.core_matrix.BASE_COMPONENTS if full else nightly.core_matrix.SMOKE_COMPONENTS
    rows = nightly.core_matrix.component_plan(components, [1], include_k6, 30, True, nightly.core_matrix.ALL_TIERS, 30 if include_k6 else 0)
    return dict(qualified=True, k7_complete_scope=True, dry_run=False, simulation=False,
                components=[dict(row, exit_status=0, qualified=True, timed_out=False, panic_detected=False)
                            for row in rows])


class NightlyContract(unittest.TestCase):
    def test_strict_all_status_zero(self):
        for kwargs in (dict(), dict(full=True), dict(full=True, include_k6=True)):
            self.strict(matrix_record(**kwargs), **kwargs)

    def strict(self, record, full=False, include_k6=False):
        flags = dict(full=full, include_k6=include_k6)
        self.assertTrue(nightly.matrix_passed(0, record, **flags))
        for status in (False, None, 1, -9):
            self.assertFalse(nightly.matrix_passed(status, record, **flags))
        for key, value in (('exit_status', None), ('exit_status', False), ('exit_status', 124),
                           ('timed_out', True), ('panic_detected', True), ('qualified', False)):
            changed = deepcopy(record)
            changed['components'][0][key] = value
            self.assertFalse(nightly.matrix_passed(0, changed, **flags), key)
        for key in ('qualified', 'k7_complete_scope'):
            changed = deepcopy(record)
            changed[key] = False
            self.assertFalse(nightly.matrix_passed(0, changed, **flags))
        for key in ('simulation', 'dry_run'):
            changed = deepcopy(record)
            changed[key] = True
            self.assertFalse(nightly.matrix_passed(0, changed, **flags))
        record['components'].pop()
        self.assertFalse(nightly.matrix_passed(0, record, **flags))

    def test_source_configuration_and_selected_manifest_identity(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            pair = root / 'build/pair'
            pair.mkdir(parents=True)
            manifest = pair / 'manifest.json'
            manifest.write_text('sealed input')
            for name in ('core', 'kernel', 'kmod', 'tools', 'config', 'fixtures', 'scripts'):
                directory = root / name
                directory.mkdir()
                source = directory / 'source.c'
                source.write_text('original')
                before = source_fingerprint(root, [pair], {})
                source.write_text('changed')
                self.assertNotEqual(before, source_fingerprint(root, [pair], {}), name)
            before = source_fingerprint(root, [pair], {})
            manifest.write_text('changed manifest')
            self.assertNotEqual(before, source_fingerprint(root, [pair], {}))
            self.assertNotEqual(source_fingerprint(root, [pair], {'CFLAGS': '-O2'}),
                                source_fingerprint(root, [pair], {'CFLAGS': '-O3'}))
            before = source_fingerprint(root, [pair], {})
            cache = root / 'core/build/generated.o'
            cache.parent.mkdir()
            cache.write_bytes(b'not source')
            self.assertEqual(before, source_fingerprint(root, [pair], {}))

    def test_removed_options_and_narrowed_scope_fail(self):
        for arguments in (['probe-translation-lifecycle-stress'], ['--backend', 'legacy'],
                          ['--matrix-only'], ['--runs', '0'], ['--components', 'k0'], ['--include-k6'], ['--full', '--components', 'k0'],
                          ['--full', '--include-k6', '--k6-runs-11', '29'], ['--full', '--include-k6', '--k6-runs-110', '29'], ['--tiers', '14,11,14m'],
                          ['--tiers', '14,11,11.0'], ['--tiers', '14,11,11.0,14m,14m']):
            with redirect_stderr(io.StringIO()), self.assertRaises(SystemExit) as error:
                nightly.main(arguments)
            self.assertEqual(error.exception.code, 2)

    def test_two_full_matrix_runs_and_source_stability(self):
        for fingerprints, expected_count, expected_pass in ((['same'] * 3, 2, True),
                                                            (['before', 'after'], 1, False)):
            with tempfile.TemporaryDirectory() as temporary:
                root = Path(temporary)
                output = root / 'nightly.json'
                def simulated_matrix(args, repo):
                    self.assertTrue(args.include_production)
                    self.assertEqual(args.components, ['smoke'])           # the default release check is the smoke: no K6 rows, no per-gate rows
                    self.assertFalse(args.include_k6)
                    self.assertEqual(args.k6_runs_110, 0)
                    self.assertEqual(set(args.tiers), {'14', '11', '11.0', '14m'})
                    args.output.write_text(json.dumps(matrix_record()))
                    return 0
                arguments = ['--execute', '--runs', '2', '--driver-sha', 'sealed', '--blob-pair', str(root),
                             '--pair-name', 'unit-only', '--slots', '1', '--output', str(output)]
                selected = []
                with patch.object(nightly, 'source_fingerprint',
                                  side_effect=lambda paths: (selected.append(paths), fingerprints.pop(0))[1]), \
                        patch.object(nightly.core_matrix, 'run', side_effect=simulated_matrix) as run, \
                        patch.object(nightly, 'append_json_line'), redirect_stdout(io.StringIO()):
                    status = nightly.main(arguments)
                self.assertEqual(run.call_count, expected_count)
                result = json.loads(output.read_text())
                self.assertEqual(result['passed'], expected_pass)
                self.assertEqual(status, 0 if expected_pass else 1)
                self.assertEqual(result['required_consecutive_runs'], 2)
                self.assertEqual(selected[0], (root.resolve(), root.resolve().with_name(root.name + '-test')))


    def test_partial_thirty_row_matrix_is_not_complete_evidence(self):
        rows = nightly.core_matrix.component_plan(nightly.core_matrix.BASE_COMPONENTS, [1], True)
        record = matrix_record()
        record['components'] = [dict(row, exit_status=0, qualified=True, timed_out=False,
                                     panic_detected=False) for row in rows]
        self.assertFalse(nightly.matrix_passed(0, record))

    def test_stock_110_tier_is_part_of_the_required_set(self):
        record = matrix_record(full=True, include_k6=True)
        flags = dict(full=True, include_k6=True)
        ids = {row['id'] for row in record['components']}
        self.assertEqual(len(record['components']), 72 + 18 + 30 + 3)
        self.assertEqual(len(ids), 72 + 18 + 30 + 3)                  # unique ids: no collision between 11.4 and 11.0 rows
        self.assertEqual({row['id'] for row in record['components'] if row['tier'] == '11.0'} -
                         {row['id'] for row in record['components'] if row['component'] == 'k6'},
                         {row['id'].replace('-11', '-11.0') for row in record['components']
                          if row['tier'] == '11' and row['component'] != 'k6'})
        self.assertEqual(sum(1 for row in record['components'] if row['component'] == 'k6' and row['tier'] == '11.0'), 30)
        self.assertTrue(nightly.matrix_passed(0, record, **flags))
        for victim in ('k6-11.0-r17', 'k5-network-package-production-11.0', 'k3-11.0', 'k1-production-11.0'):
            changed = deepcopy(record)
            changed['components'] = [row for row in changed['components'] if row['id'] != victim]
            self.assertFalse(nightly.matrix_passed(0, changed, **flags), victim)
        legacy = [row for row in record['components'] if row['tier'] != '11.0']      # the 72-row v16.2 shape is no longer complete
        self.assertFalse(nightly.matrix_passed(0, dict(record, components=legacy), **flags))
        self.assertEqual(len(legacy), 74)        # + K0-pagecache on 14 and 11


    def test_smoke_is_one_production_row_per_tier(self):
        record = matrix_record()
        self.assertEqual([row['id'] for row in record['components']], ['smoke-14', 'smoke-11', 'smoke-11.0', 'smoke-14m'])
        self.assertTrue(all(row['variant'] == 'core' and row['production'] for row in record['components']))
        self.assertTrue(nightly.matrix_passed(0, record))
        for victim in ('smoke-14', 'smoke-11.0', 'smoke-14m'):
            changed = deepcopy(record)
            changed['components'] = [row for row in changed['components'] if row['id'] != victim]
            self.assertFalse(nightly.matrix_passed(0, changed), victim)
        self.assertFalse(nightly.matrix_passed(0, record, full=True))          # a smoke record is not the per-gate matrix
        for row in ('smoke', 'k0'):
            with self.assertRaises(ValueError):
                nightly.core_matrix.component_plan(['smoke', row] if row != 'smoke' else ['smoke', 'k0'], [1])
        with self.assertRaises(ValueError):
            nightly.core_matrix.component_plan(['smoke'], [1], include_k6=True)


if __name__ == '__main__':
    unittest.main()
