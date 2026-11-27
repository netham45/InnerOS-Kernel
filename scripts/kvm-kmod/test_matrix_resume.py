#!/usr/bin/env python3
"""Temporary, explicitly simulated matrix evidence; no drivers or VMs execute."""

import hashlib
import json
from pathlib import Path
import tempfile
import unittest

from matrix_resume import collect_completed


class MatrixResumeTests(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory(prefix='matrix-resume-simulated-')
        self.addCleanup(temporary.cleanup)
        self.root = Path(temporary.name)
        self.artifacts = self.root / 'interrupted-run'
        self.artifacts.mkdir()
        self.path = self.root / 'matrix.json'
        self.commit = 'simulated-source-commit-not-a-real-revision'
        self.drivers = {f'scripts/core-k{number}.py': f'SIMULATED DRIVER {number}\n'.encode()
                        for number in range(7)}
        self.hashes = {name: hashlib.sha256(data).hexdigest() for name, data in self.drivers.items()}
        self.blobs = {variant: hashlib.sha256(('SIMULATED BLOB ' + variant).encode()).hexdigest()
                      for variant in ('core', 'core-test')}
        self.aggregate = {
            'driver_commit': self.commit, 'artifacts': str(self.artifacts),
            'drivers': dict(self.hashes), 'simulation': True,
            'blob_pair': {'variants': {variant: {'blob_sha256': sha} for variant, sha in self.blobs.items()}},
            'components': [],
        }

    def row(self, component='k0', tier='14', **updates):
        row = {
            'id': component + '-' + tier, 'component': component, 'tier': tier,
            'variant': 'core' if component in ('k1-production', 'k5-network-package', 'k6') else 'core-test',
            'source_commit': self.commit, 'driver_sha256': dict(self.hashes),
            'exit_status': 0, 'timed_out': False, 'qualified': True,
            'actions': [{'action': 'SIMULATED reset', 'ok': True}],
            'source_view_removed': True, 'simulation': True,
        }
        row.update(updates)
        return row

    def result(self, row, directory=None):
        directory = directory or self.artifacts / row['id']
        directory.mkdir(parents=True, exist_ok=True)
        path = directory / 'result.json'
        path.write_text(json.dumps(row))
        return path

    def collect(self, **updates):
        self.path.write_text(json.dumps(self.aggregate))
        arguments = dict(record_path=self.path, source_commit=self.commit,
                         driver_bytes=self.drivers, blob_sha_by_variant=self.blobs)
        arguments.update(updates)
        return collect_completed(**arguments)

    def test_production_counterparts_retain_actual_blob_binding(self):
        for component in ('k0', 'k2', 'k3', 'k4', 'k5-tty-pty', 'k5-socket', 'k5-rfb', 'k5-network-package'):
            row = self.row(component, production=True, blob_qualification='production', variant='core',
                           id=component + '-production-14', blob_sha256=self.blobs['core'])
            self.result(row)
        recovered = self.collect()
        self.assertEqual(len(recovered), 8)
        self.assertTrue(all(row['blob_sha256'] == self.blobs['core'] for row in recovered.values()))

    def test_network_test_counterpart_is_not_mislabelled_production(self):
        row = self.row('k5-network-package', variant='core-test', blob_qualification='test',
                       blob_sha256=self.blobs['core-test'])
        self.result(row)
        self.assertEqual(self.collect()[row['id']]['variant'], 'core-test')

    def test_component_blob_binding_mismatch_is_rejected(self):
        self.result(self.row(blob_sha256='0' * 64))
        with self.assertRaisesRegex(ValueError, 'component blob checksum mismatch'):
            self.collect()

    def test_production_mode_cannot_claim_test_qualification(self):
        self.result(self.row('k2', id='k2-production-14', production=True,
                             blob_qualification='test', variant='core'))
        with self.assertRaises(ValueError):
            self.collect()

    def test_interrupted_aggregate_retains_success_and_failure_exactly(self):
        passed = self.row()
        failed = self.row('k3', '11', exit_status=7, qualified=False, error='SIMULATED failure')
        passed_path, failed_path = self.result(passed), self.result(failed)
        # The aggregate was saved before this worker finished its component group.
        self.aggregate['components'] = [self.row(status='planned', exit_status=None,
                                                 qualified=False, source_view_removed=False)]
        before = {path: path.read_bytes() for path in (passed_path, failed_path)}
        recovered = self.collect()
        self.assertEqual(recovered, {
            passed['id']: dict(passed, reused_from=str(passed_path)),
            failed['id']: dict(failed, reused_from=str(failed_path)),
        })
        self.assertEqual({path: path.read_bytes() for path in before}, before)
        self.assertEqual(json.loads(self.path.read_text()), self.aggregate)

    def test_aggregate_only_completed_failure_is_retained(self):
        row = self.row('k2', status='completed', exit_status=-9, qualified=False, timed_out=True)
        self.aggregate['components'] = [row]
        self.assertEqual(self.collect()[row['id']], dict(row, reused_from=str(self.path)))

    def test_result_takes_precedence_without_normalizing_status(self):
        row = self.row()
        self.aggregate['components'] = [dict(row, status='completed')]
        path = self.result(row)
        self.assertEqual(self.collect()[row['id']], dict(row, reused_from=str(path)))

    def test_active_source_is_skipped_and_untouched(self):
        row = self.row(status='completed')
        self.aggregate['components'] = [row]
        path = self.result(row)
        source = path.parent / 'source'
        source.mkdir()
        marker = source / 'still-active'
        marker.write_text('SIMULATED ACTIVE SOURCE\n')
        self.assertEqual(self.collect(), {})
        self.assertEqual(marker.read_text(), 'SIMULATED ACTIVE SOURCE\n')
        self.assertTrue(path.exists())

    def test_unfinished_and_uncleaned_rows_are_skipped(self):
        self.aggregate['components'] = [self.row(status='planned', exit_status=None,
                                                 qualified=False, source_view_removed=False)]
        self.result(self.row('k1', qualified=False, source_view_removed=False))
        self.assertEqual(self.collect(), {})

    def test_discovery_is_immediate_and_ignores_source_cache_and_k6(self):
        for relative in ('source-cache/commit/k0-14', 'source/k0-14', 'other/nested/k1-14', 'k6-11'):
            directory = self.artifacts / relative
            directory.mkdir(parents=True)
            (directory / 'result.json').write_text('not JSON: must never be opened')
        self.aggregate['components'] = [{'component': 'k6', 'status': 'planned'}]
        self.assertEqual(self.collect(), {})

    def test_legacy_source_commit_uses_aggregate_driver_commit(self):
        row = self.row()
        row.pop('source_commit')
        self.result(row)
        self.assertIn(row['id'], self.collect())
        self.aggregate['driver_commit'] = 'different-simulated-source'
        with self.assertRaisesRegex(ValueError, 'source commit mismatch'):
            self.collect()

    def test_explicit_changed_source_is_rejected(self):
        self.result(self.row(source_commit='different-simulated-source'))
        with self.assertRaisesRegex(ValueError, 'source commit mismatch'):
            self.collect()

    def test_changed_sealed_pair_is_rejected_even_without_completed_rows(self):
        for variant in self.blobs:
            with self.subTest(variant=variant):
                expected = dict(self.blobs, **{variant: 'changed-sealed-blob'})
                with self.assertRaisesRegex(ValueError, 'sealed blob checksum mismatch'):
                    self.collect(blob_sha_by_variant=expected)
        del self.aggregate['blob_pair']['variants']['core-test']
        with self.assertRaisesRegex(ValueError, 'sealed blob pair'):
            self.collect()

    def test_changed_or_missing_baseline_driver_is_rejected(self):
        row = self.row('k5-socket')
        for name in ('scripts/core-k5.py', 'scripts/core-k0.py'):
            with self.subTest(driver=name):
                changed = dict(self.drivers, **{name: b'SIMULATED CHANGED DRIVER\n'})
                self.result(row)
                with self.assertRaisesRegex(ValueError, 'driver checksum mismatch'):
                    self.collect(driver_bytes=changed)
        del row['driver_sha256']['scripts/core-k5.py']
        self.result(row)
        with self.assertRaisesRegex(ValueError, 'driver checksum mismatch'):
            self.collect()

    def test_missing_driver_mapping_is_not_inferred_for_executed_row(self):
        row = self.row()
        row.pop('driver_sha256')
        self.result(row)
        with self.assertRaisesRegex(ValueError, 'missing driver_sha256'):
            self.collect()

    def test_new_k6_driver_does_not_invalidate_baselines(self):
        row = self.row()
        self.result(row)
        changed = dict(self.drivers, **{'scripts/core-k6.py': b'SIMULATED NEW K6 DRIVER\n'})
        self.assertIn(row['id'], self.collect(driver_bytes=changed))

    def blocked(self):
        row = self.row('k5-network-package', status='blocked', exit_status=None,
                       qualified=False, actions=[], blocked_on=['k2-14'])
        for key in ('driver_sha256', 'source_view_removed', 'actions'):
            row.pop(key)
        return row

    def test_blocked_aggregate_keeps_null_exit_and_actual_failure_status(self):
        row = self.blocked()
        self.aggregate['components'] = [row]
        self.assertEqual(self.collect()[row['id']], dict(row, reused_from=str(self.path)))
        self.assertNotIn('source_view_removed', self.collect()[row['id']])
        self.assertIsNone(self.collect()[row['id']]['exit_status'])

    def test_blocked_aggregate_driver_mismatch_is_rejected(self):
        self.aggregate['components'] = [self.blocked()]
        self.aggregate['drivers']['scripts/core-k5.py'] = 'changed-driver'
        with self.assertRaisesRegex(ValueError, 'driver checksum mismatch'):
            self.collect()

    def test_blocked_aggregate_cannot_claim_success_or_vm_actions(self):
        for updates in ({'qualified': True}, {'exit_status': 0}, {'timed_out': True},
                        {'actions': [{'action': 'SIMULATED up'}]}):
            with self.subTest(updates=updates):
                self.aggregate['components'] = [dict(self.blocked(), **updates)]
                with self.assertRaisesRegex(ValueError, 'blocked record claims'):
                    self.collect()

    def test_null_exit_without_explicit_block_is_not_completed(self):
        row = self.row(status='completed', exit_status=None, actions=[], qualified=False,
                       error='SIMULATED blocked prerequisite')
        self.aggregate['components'] = [row]
        with self.assertRaisesRegex(ValueError, 'null exit'):
            self.collect()

    def test_finalized_result_preserves_pre_vm_failure(self):
        row = self.row(exit_status=None, actions=[], qualified=False, error='SIMULATED source preparation failure')
        path = self.result(row)
        self.assertEqual(self.collect()[row['id']], dict(row, reused_from=str(path)))

    def test_invalid_identity_directory_and_conflicting_records_fail_closed(self):
        valid = self.row()
        for updates in ({'id': 'wrong-id'}, {'tier': '15'}, {'variant': 'core'},
                        {'component': 'k5-unknown'}, {'component': 'k3', 'tier': '14m'}):
            with self.subTest(updates=updates):
                self.aggregate['components'] = [dict(valid, **updates)]
                with self.assertRaisesRegex(ValueError, 'component identity'):
                    self.collect()
        self.aggregate['components'] = [valid]
        self.result(dict(valid, id='k0-11', tier='11'), self.artifacts / valid['id'])
        with self.assertRaisesRegex(ValueError, 'directory does not match'):
            self.collect()
        self.result(dict(valid, exit_status=7, qualified=False))
        with self.assertRaisesRegex(ValueError, 'conflicting terminal records'):
            self.collect()

    def test_duplicate_and_malformed_records_fail_closed(self):
        self.aggregate['components'] = [self.row(), self.row()]
        with self.assertRaisesRegex(ValueError, 'duplicate component'):
            self.collect()
        self.aggregate['components'] = []
        path = self.result(self.row())
        path.write_text('{broken SIMULATED JSON')
        with self.assertRaisesRegex(ValueError, 'cannot read matrix evidence'):
            self.collect()

    def test_relative_artifacts_are_relative_to_aggregate(self):
        row = self.row()
        self.result(row)
        self.aggregate['artifacts'] = self.artifacts.name
        self.assertIn(row['id'], self.collect())

    def test_missing_inputs_and_contradictory_qualification_fail_closed(self):
        self.result(self.row(exit_status=7, qualified=True))
        with self.assertRaisesRegex(ValueError, 'qualification contradicts'):
            self.collect()
        self.result(self.row())
        with self.assertRaisesRegex(ValueError, 'expected bytes missing'):
            self.collect(driver_bytes={'scripts/core-k6.py': b'SIMULATED K6 ONLY\n'})


if __name__ == '__main__':
    unittest.main()
