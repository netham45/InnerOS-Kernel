#!/usr/bin/env python3
"""Host-only K6 matrix bookkeeping tests; never execute a driver or VM."""
import json
from pathlib import Path
import tempfile
import unittest
from unittest.mock import patch
from types import SimpleNamespace

import core_matrix as matrix


class SimulatedBackend:
    def __init__(self, count, *, unqualified=False, panic=False, timed_out=False, capture_error=False, dead=False):
        self.count = count
        self.unqualified = unqualified
        self.panic = panic
        self.driver_budget = None
        self.timed_out = timed_out
        self.driver_timeout = None
        self.actions = []
        self.capture_error = capture_error
        self.capture_directory = None
        self.dead = dead

    def host_load(self):
        self.load_samples = getattr(self, 'load_samples', 0) + 1
        return {'sample': self.load_samples}

    def recovery_budget(self, source):
        assert (source / 'scripts/core-k6.py').read_bytes() == b'SIMULATED follow-up driver\n'
        assert (source / 'kmod/native-marker').read_bytes() == b'SIMULATED base native source\n'
        return 7

    def control(self, source, row, action, extra, directory, budget, *, deadline=None):
        self.actions.append(action)
        assert deadline is not None
        if action == 'run':
            script = extra[-1]
            for command in ('logs', 'console read-out', 'snapshot core', 'snapshot tasks', 'snapshot census', 'procstat -kka'):
                assert command in script
            assert 'halt' not in script and 'reset' not in script
            assert 'timeout -s KILL 4' in script
            self.capture_directory = directory
            if self.capture_error:
                raise RuntimeError('SIMULATED diagnostic transport failure')
        if action == 'reset' and self.capture_directory is not None:
            assert (self.capture_directory / 'capture.json').is_file(), 'reset preceded banked diagnostics'
        return {'ok': True, 'exit_status': 0, 'timed_out': False,
                'panic_detected': False, 'action': action, 'simulation': True}

    def driver(self, command, source, directory, budget, *, timeout=None):
        assert command[command.index('--runs') + 1] == '1'
        assert command[command.index('--run-budget') + 1] == '900'
        assert command[command.index('--stall-timeout') + 1] == '120'
        assert command[command.index('--init-timeout') + 1] == '300'
        self.driver_budget = budget
        self.driver_timeout = timeout
        with Path(command[command.index('--output') + 1]).open('a') as ledger:
            for index in range(self.count):
                ledger.write(json.dumps({'kind': 'summary', 'simulation': True,
                    'qualified': not (self.unqualified and index == 0),
                    'dead_detected': self.dead,
                    'nested': {'panic_detected': self.panic and index == 0}}) + '\n')
        return {'exit_status': -9 if self.timed_out else 0, 'timed_out': self.timed_out, 'simulation': True}


class K6MatrixTests(unittest.TestCase):
    def exercise(self, count, **options):
        with tempfile.TemporaryDirectory(prefix='matrix-k6-bookkeeping-') as temporary:
            root = Path(temporary)
            shared = root / 'shared'
            (shared / 'scripts').mkdir(parents=True)
            original = shared / 'scripts/core-k6.py'
            original.write_bytes(b'SIMULATED base driver\n')
            original.chmod(0o444)
            (shared / 'kmod').mkdir()
            (shared / 'kmod/native-marker').write_bytes(b'SIMULATED base native source\n')
            pair = root / 'pair'
            pair.mkdir()
            backend = SimulatedBackend(count, **options)
            row = {'id': 'k6-11-r1', 'component': 'k6', 'tier': '11', 'slot': 1,
                   'variant': 'core', 'runs': 1, 'source_commit': 'SIMULATED-base',
                   'driver_commit': 'SIMULATED-follow-up'}
            result = matrix.execute_component(row, directory=root / 'component',
                shared_source=shared, drivers={'scripts/core-k6.py': b'SIMULATED follow-up driver\n'},
                pair=pair, backend=backend, run_id='SIMULATED')
            self.assertEqual(original.read_bytes(), b'SIMULATED base driver\n')
            self.assertEqual(backend.driver_budget, 7)
            self.assertLessEqual(backend.driver_timeout, 900 - 3 * matrix.STOP_BUDGET_SECONDS)
            self.assertGreater(backend.driver_timeout, 700)
            failed = count != 1 or any(options.values())
            self.assertEqual(backend.actions, ['reset', 'run', 'reset'] if failed else ['reset', 'reset'])
            if failed:
                capture = Path(result['failure_capture_path'])
                self.assertTrue((capture / 'capture.json').is_file())
                self.assertTrue(capture.is_relative_to(root / 'component/driver-artifacts'))
            self.assertEqual(result['source_commit'], 'SIMULATED-base')
            self.assertEqual(result['driver_commit'], 'SIMULATED-follow-up')
            self.assertTrue(result['source_view_removed'])
            self.assertEqual(result['summary_count'], count)
            self.assertEqual(len(result['summaries']), count)
            self.assertTrue(result['simulation'])
            return result

    def test_exactly_one_passing_summary_is_required(self):
        self.assertTrue(self.exercise(1)['qualified'])

    def test_every_row_records_the_host_load_at_start_and_end(self):
        result = self.exercise(1)
        self.assertEqual(result['host_load'], {'start': {'sample': 1}, 'end': {'sample': 2}})

    def test_host_load_sample_parses_both_hosts_and_never_raises(self):
        done = SimpleNamespace(returncode=0, stdout='12.44 12.38 11.85 15/1405 616303\n7\n14\n', stderr='')
        sample = matrix.host_load_sample('kvmhost', runner=lambda *a, **k: done)
        self.assertEqual(sample['kvmhost'], {'loadavg': [12.44, 12.38, 11.85], 'runnable': 15, 'tasks': 1405, 'qemu_guests': 7, 'cpus': 14})
        self.assertIn('loadavg', sample['workstation'])
        def broken(*args, **kwargs):
            raise OSError('no route')
        self.assertEqual(matrix.host_load_sample('kvmhost', runner=broken)['kvmhost'], {'error': 'no route'})
        garbage = SimpleNamespace(returncode=0, stdout='nope', stderr='')
        self.assertIn('error', matrix.host_load_sample('kvmhost', runner=lambda *a, **k: garbage)['kvmhost'])
        partial = SimpleNamespace(returncode=255, stdout='12.44 12.38 11.85 15/1405 616303\n7\n14\n', stderr='Connection reset')   # parseable text but ssh failed: not a valid sample
        failed = matrix.host_load_sample('kvmhost', runner=lambda *a, **k: partial)['kvmhost']
        self.assertEqual(list(failed), ['error'])
        self.assertIn('255', failed['error'])
        self.assertIn('Connection reset', failed['error'])

    def test_missing_summary_fails(self):
        self.assertFalse(self.exercise(0)['qualified'])

    def test_multiple_summaries_fail(self):
        self.assertFalse(self.exercise(2)['qualified'])

    def test_failed_summary_cannot_be_hidden_by_zero_exit(self):
        self.assertFalse(self.exercise(1, unqualified=True)['qualified'])

    def test_nested_panic_cannot_be_hidden_by_zero_driver_exit(self):
        self.assertFalse(self.exercise(1, panic=True)['qualified'])

    def test_outer_timeout_is_failed_without_retry_or_fake_driver_success(self):
        result = self.exercise(1, timed_out=True)
        self.assertFalse(result['qualified'])
        self.assertTrue(result['budget_exceeded'])
        self.assertEqual(result['exit_status'], -9)
        self.assertFalse(result['matrix_summary']['qualified'])

    def test_plan_has_seven_independent_single_run_rows(self):
        rows = matrix.component_plan(matrix.BASE_COMPONENTS, [1, 2, 3, 4], True)
        k6 = [row for row in rows if row['component'] == 'k6']
        self.assertEqual(len(rows), 32)       # 23 + 2 K0-pagecache (14, 11) + 7 K6
        self.assertEqual([row['id'] for row in k6],
                         [f'k6-11-r{i}' for i in range(1, 6)] + ['k6-14-r1', 'k6-14-r2'])
        self.assertTrue(all(row['runs'] == 1 and row['wall_timeout_seconds'] == 900 for row in k6))

    def test_110_plan_and_groups_are_derived_not_hard_coded(self):
        rows = matrix.component_plan(matrix.BASE_COMPONENTS, [1, 4, 6], True, 30, True, matrix.ALL_TIERS, 30)
        self.assertEqual(len(rows), 72 + 18 + 30 + 3)
        self.assertEqual(len({row['id'] for row in rows}), len(rows))
        self.assertEqual({row['variant'] for row in rows if row['tier'] == '11.0' and not row.get('production') and row['component'] != 'k6'
                          and row['component'] not in ('k1-production', 'k0-pagecache')}, {'core-test'})      # one pair: same variants as 11.4
        self.assertFalse([row for row in rows if row['tier'] == '11.0' and row['id'].endswith('14m')])
        self.assertEqual(len([row for row in rows if row['tier'] == '11.0']), 19 + 30)
        k6 = [dict(row, qualified=True, summary_count=1) for row in rows if row['component'] == 'k6']
        groups = matrix.k6_group_results(k6, 30, 30)
        self.assertEqual(sorted(groups), ['11', '11.0', '14'])
        self.assertTrue(all(group['qualified'] for group in groups.values()))
        self.assertEqual(groups['11.0']['required_runs'], 30)
        short = [row for row in k6 if row['id'] != 'k6-11.0-r7']
        self.assertFalse(matrix.k6_group_results(short, 30, 30)['11.0']['qualified'])
        self.assertTrue(matrix.k6_group_results(short, 30, 30)['11']['qualified'])
        self.assertEqual(sorted(matrix.k6_group_results(k6, 30)), ['11', '14'])               # 11.0 only when requested
        for bad in (dict(k6_runs_110=0), dict(tiers=('14', '11'), k6_runs_110=30), dict(tiers=('14', '11', '11.0', '11.0'), k6_runs_110=30),
                    dict(tiers=('14', '9'), k6_runs_110=0)):
            with self.assertRaises(ValueError):
                matrix.component_plan(matrix.BASE_COMPONENTS, [1], True, 30, True, **{'tiers': matrix.ALL_TIERS, **bad})

    def test_native_outer_deadline_never_adds_recovery_to_explicit_cap(self):
        backend = matrix.NativeBackend(SimpleNamespace(component_timeout=14400), {})
        with patch.object(matrix, 'run_process', return_value={'simulation': True}) as run:
            backend.driver(['SIMULATED'], Path('/unused'), Path('/unused'), 1134, timeout=123)
        self.assertEqual(run.call_args.kwargs['timeout'], 123)

    def test_wakelat_group_gate_is_the_median_not_one_row(self):
        def rows_with(p50s, gaps=None, tier='11', ns=None):
            gaps = gaps or [60] * len(p50s)
            ns = ns or [1490] * len(p50s)
            plan = [row for row in matrix.component_plan(['k6'], [1, 2, 3, 4], True, len(p50s)) if row['tier'] == tier]
            self.assertEqual(len(plan), len(p50s))
            return [dict(row, qualified=True, summary_count=1,
                         summary=dict(probes=dict(records=[dict(measurement=dict(probe='getppid')),
                                                          dict(measurement=dict(probe='wakelat_prof', n=n, p50_us=p50, waker_gaps=gap))])))
                    for row, p50, gap, n in zip(plan, p50s, gaps, ns)]
        today = [17, 18, 20, 17, 19]                                     # 30 rows of 15-21 us in matrix #3
        groups = matrix.k6_group_results(rows_with(today, [67, 69, 111, 92, 64]), 5)
        self.assertTrue(groups['11']['qualified'])
        self.assertEqual((groups['11']['wakelat_p50_median_us'], groups['11']['wakelat_p50_group_limit_us']), (18, 22))
        self.assertEqual((groups['11']['wakelat_gaps_median'], groups['11']['wakelat_gaps_group_limit']), (69, 300))
        self.assertEqual(groups['11']['wakelat_gaps_samples'], [64, 67, 69, 92, 111])
        self.assertTrue(matrix.k6_group_results(rows_with([17, 18, 25, 17, 19]), 5)['11']['qualified'])               # one 25 us outlier row
        self.assertTrue(matrix.k6_group_results(rows_with([17, 18, 25, 25, 19]), 5)['11']['qualified'])               # median 19
        self.assertTrue(matrix.k6_group_results(rows_with([22, 22, 22, 22, 22]), 5)['11']['qualified'])               # exactly the p50 limit
        self.assertTrue(matrix.k6_group_results(rows_with(today, [60, 987, 141, 80, 70]), 5)['11']['qualified'])     # the k6-11.0-r20 row (987 gaps): one noisy row passes
        self.assertTrue(matrix.k6_group_results(rows_with(today, [60, 987, 1100, 80, 70]), 5)['11']['qualified'])    # two noisy rows pass (median 80)
        self.assertTrue(matrix.k6_group_results(rows_with(today, [300] * 5), 5)['11']['qualified'])                   # exactly the gaps limit
        for pre_fix in ([25, 26, 28, 30, 27], [25, 25, 25, 17, 18], [23, 23, 23, 23, 23]):                         # the pre-fix wake path (p50 25-30) / a median p50 above the limit
            group = matrix.k6_group_results(rows_with(pre_fix), 5)['11']
            self.assertFalse(group['qualified'], pre_fix)
            self.assertFalse(group['wakelat_group_ok'], pre_fix)
        for gaps in ([700, 900, 1150, 800, 750], [301] * 5, [60, 400, 500, 80, 450]):                              # pre-fix gap counts (700-1150) / a median above 300, p50 fine
            group = matrix.k6_group_results(rows_with(today, gaps), 5)['11']
            self.assertFalse(group['qualified'], gaps)
            self.assertFalse(group['wakelat_group_ok'], gaps)
        # the sample-count rule: a loaded VM host left single rows at n = 748-806 of 1500 (matrix #5 k6-11.0-r1/r3, p50 26, gaps fine): such rows pass, the MEDIAN n of a tier must reach 1000
        shaped = matrix.k6_group_results(rows_with([26, 18, 26, 17, 19], [200, 60, 90, 80, 70], ns=[806, 1490, 748, 1490, 1480]), 5)['11']
        self.assertTrue(shaped['qualified'] and shaped['wakelat_n_ok'] and shaped['wakelat_group_ok'], shaped)       # r1/r3-shaped rows (806, 748) in a normal group: median n 1480
        self.assertEqual((shaped['wakelat_n_median'], shaped['wakelat_n_group_min'], shaped['wakelat_n_samples']), (1480, 1000, [748, 806, 1480, 1490, 1490]))
        for ns in ([806, 748, 900, 1490, 1490], [300] * 5, [999] * 5):                                               # median n below 1000 fails the tier, everything else fine
            weak = matrix.k6_group_results(rows_with(today, ns=ns), 5)['11']
            self.assertFalse(weak['qualified'], ns)
            self.assertFalse(weak['wakelat_n_ok'] or weak['wakelat_group_ok'], ns)
        self.assertTrue(matrix.k6_group_results(rows_with(today, ns=[1000] * 5), 5)['11']['qualified'])               # exactly the floor
        nomiss = rows_with(today)
        del nomiss[1]['summary']['probes']['records'][1]['measurement']['n']                                        # one row lacking n while the others carry it cannot be judged
        self.assertFalse(matrix.k6_group_results(nomiss, 5)['11']['qualified'])
        self.assertEqual(matrix.wakelat_n_gate([dict(id='plan-only')]), (True, None, []))
        both = matrix.k6_group_results(rows_with([26, 28, 30, 25, 27], [900, 700, 1150, 800, 750]), 5)['11']        # the old path exactly: p50 25-30 AND gaps 700+
        self.assertFalse(both['wakelat_group_ok'])
        missing = rows_with(today)
        missing[2]['summary']['probes']['records'] = []                  # a qualified real row without its measurement cannot be judged
        self.assertFalse(matrix.k6_group_results(missing, 5)['11']['qualified'])
        self.assertEqual(matrix.wakelat_group_gate([dict(id='plan-only')]), (True, None, [], None, []))      # plan-level dicts carry no summaries: nothing to judge
        even = matrix.wakelat_group_gate([dict(summary=dict(probes=dict(records=[dict(measurement=dict(probe='wakelat_prof', p50_us=v, waker_gaps=g))]))) for v, g in ((20, 100), (24, 300))])
        self.assertEqual(even, (True, 22.0, [20, 24], 200.0, [100, 300]))                                     # even group: mean of the middle pair

    def _paired(self, cand, ref, tier='11', load=(10.0, 10.0), cload=None, **row_overrides):
        """candidate (p50, gaps, n) and control (p50, gaps, n) rows of one tier, interleaved as planned, every row carrying its host_load record."""
        plan = [row for row in matrix.component_plan(['k6'], [1, 2, 3, 4], True, len(cand), False, ('11',), 0, True) if row['tier'] == tier]
        self.assertEqual([row['id'] for row in plan], [f'k6-{tier}-{kind}{i}' for i in range(1, len(cand) + 1) for kind in 'rc'])
        self.assertEqual({row['id']: row['variant'] for row in plan}['k6-11-c1'], 'core-ref')
        out = []
        for row in plan:
            control = bool(row.get('control'))
            p50, gaps, n = (ref if control else cand)[row['repeat'] - 1]
            ld = (cload or load) if control else load
            out.append(dict(row, qualified=True, summary_count=1,
                            host_load=dict(start=dict(kvmhost=dict(loadavg=[ld[0], 0, 0], cpus=14)), end=dict(kvmhost=dict(loadavg=[ld[1], 0, 0], cpus=14))),
                            summary=dict(probes=dict(records=[dict(measurement=dict(probe='wakelat_prof', n=n, p50_us=p50, waker_gaps=gaps))])), **row_overrides))
        return out

    def test_paired_control_gate(self):
        quiet = [(17, 60, 1490)] * 5
        # a load-only rise: candidate AND reference degrade together (the matrix #5 11.0 shape: p50 21, gaps 356, n 1349 at load 19) -> the pair passes, the absolute numbers are not judged
        loaded = [(21, 356, 1349)] * 5
        group = matrix.k6_group_results(self._paired(loaded, loaded, load=(19.0, 19.5)), 5)['11']
        self.assertTrue(group['qualified'] and group['wakelat_pair_ok'], group)
        self.assertEqual((group['wakelat_pair']['gaps_ratio_median'], group['wakelat_pair']['p50_ratio_median'], group['wakelat_pair']['n_ratio_median']), (1.0, 1.0, 1.0))
        self.assertEqual((group['wakelat_measurable_rows'], group['wakelat_absolute_applies'], group['host_load_max']), (0, False, 19.25))   # nothing measurable: informational only
        self.assertEqual(group['control_rows'], [f'k6-11-c{i}' for i in range(1, 6)])
        # a real regression under the same load: candidate gaps 2.2x, or p50 1.3x, or n 0.8x of the reference -> fails
        for cand, why in (([(21, 780, 1349)] * 5, 'gaps'), ([(28, 356, 1349)] * 5, 'p50'), ([(21, 356, 1000)] * 5, 'n')):
            bad = matrix.k6_group_results(self._paired(cand, loaded, load=(19.0, 19.0)), 5)['11']
            self.assertFalse(bad['qualified'] or bad['wakelat_pair_ok'], why)
        # exactly the limits pass: gaps (cand+10)/(ref+10) = 1.5, p50 1.15, n 0.9
        edge = matrix.k6_group_results(self._paired([(23, 140, 900)] * 5, [(20, 90, 1000)] * 5, load=(19.0, 19.0)), 5)['11']
        self.assertTrue(edge['wakelat_pair_ok'], edge['wakelat_pair'])
        self.assertFalse(matrix.k6_group_results(self._paired([(23, 160, 900)] * 5, [(20, 90, 1000)] * 5, load=(19.0, 19.0)), 5)['11']['wakelat_pair_ok'])
        # one noisy pair does not fail the tier (median), a majority does
        noisy = [(17, 60, 1490)] * 4 + [(40, 900, 700)]
        self.assertTrue(matrix.k6_group_results(self._paired(noisy, quiet, load=(19.0, 19.0)), 5)['11']['qualified'])
        # at a MEASURABLE load the absolute medians still apply next to the pair: a regression shared by candidate and reference (both 30 us) cannot hide behind the ratio
        shared = matrix.k6_group_results(self._paired([(30, 60, 1490)] * 5, [(30, 60, 1490)] * 5, load=(8.0, 9.0)), 5)['11']
        self.assertTrue(shared['wakelat_pair_ok'] and shared['wakelat_absolute_applies'] and not shared['wakelat_absolute_ok'] and not shared['qualified'])
        # a control that measured nothing / failed its row makes that pair UNCONTROLLED: the candidate falls back to the absolute limits, the control failure is reported, and the group
        # fails only on a CANDIDATE failure (matrix #6: the reference blob's own PID 1 fault failed control row k6-11-c8)
        missing = self._paired(quiet, quiet, load=(8.0, 9.0))
        missing[1]['summary']['probes']['records'] = []
        group = matrix.k6_group_results(missing, 5)['11']
        self.assertTrue(group['qualified'] and group['uncontrolled_rows'] == ['k6-11-r1'] and group['control_failures'] == [] and group['wakelat_pair']['pairs'] == 4, group)
        self.assertTrue(matrix.k6_group_results(self._paired(quiet, quiet, load=(8.0, 9.0)), 5)['11']['qualified'])               # the intact control set passes
        dropped = self._paired(quiet, quiet, load=(8.0, 9.0))
        del dropped[1]
        self.assertFalse(matrix.k6_group_results(dropped, 5)['11']['qualified'])                                                 # a control row that never ran is still an incomplete plan
        unq = self._paired(quiet, quiet, load=(8.0, 9.0))
        unq[1]['qualified'] = False
        unq[1]['dead_detected'] = True
        group = matrix.k6_group_results(unq, 5)['11']
        self.assertTrue(group['qualified'] and group['control_failures'] == ['k6-11-c1'] and group['uncontrolled_rows'] == ['k6-11-r1'], group)   # failed control + good candidate passes
        # failed control + a BAD candidate (30 us at a measurable load, the absolute limit is 22) fails: the uncontrolled candidate is held to the absolute numbers
        bad_cand = [(30, 60, 1490)] + [(17, 60, 1490)] * 4
        bad = self._paired(bad_cand, quiet, load=(8.0, 9.0))
        bad[1]['qualified'] = False
        group = matrix.k6_group_results(bad, 5)['11']
        self.assertFalse(group['qualified'], group)
        self.assertEqual(group['control_failures'], ['k6-11-c1'])
        # evidence floor: only ONE control survived and every other candidate ran above the host's CPU count (unmeasurable) -> one pair proves nothing: not qualified;
        # the converse: 4 of 8 controls failed, the 4 other pairs and the 4 uncontrolled rows are fine and measurable -> qualified
        def eight(cand_loads, failed):
            rows = self._paired([(17, 60, 1490)] * 8, [(17, 60, 1490)] * 8, load=(8.0, 9.0))
            for row in rows:
                if row.get('control') and row['repeat'] in failed:
                    row['qualified'] = False
                if not row.get('control'):
                    ld = cand_loads[row['repeat'] - 1]
                    row['host_load'] = dict(start=dict(kvmhost=dict(loadavg=[ld, 0, 0], cpus=14)), end=dict(kvmhost=dict(loadavg=[ld, 0, 0], cpus=14)))
            return matrix.k6_group_results(rows, 8)['11']
        one_pair = eight([8.0] + [19.0] * 7, set(range(2, 9)))
        self.assertFalse(one_pair['qualified'], one_pair)
        self.assertEqual(one_pair['wakelat_evidence_rows'], 1)
        half = eight([8.0] * 8, {5, 6, 7, 8})
        self.assertTrue(half['qualified'] and half['wakelat_evidence_rows'] == 8 and len(half['control_failures']) == 4, half)
        # every control failed: no pair can be judged, the plain absolute verdict decides (good candidates pass; bad ones fail)
        allfail = self._paired(quiet, quiet, load=(8.0, 9.0))
        for row in allfail:
            if row.get('control'):
                row['qualified'] = False
        group = matrix.k6_group_results(allfail, 5)['11']
        self.assertTrue(group['qualified'] and len(group['control_failures']) == 5 and group['wakelat_pair_ok'] is None, group)
        allfail_bad = self._paired([(30, 60, 1490)] * 5, quiet, load=(8.0, 9.0))
        for row in allfail_bad:
            if row.get('control'):
                row['qualified'] = False
        self.assertFalse(matrix.k6_group_results(allfail_bad, 5)['11']['qualified'])
        # the row-level qualification of a candidate row still gates
        unc = self._paired(quiet, quiet, load=(8.0, 9.0))
        unc[0]['qualified'] = False
        self.assertFalse(matrix.k6_group_results(unc, 5)['11']['qualified'])

    def test_load_aware_absolute_gate_without_controls(self):
        def rows_at(loads, shape=(21, 356, 1349)):
            plan = [row for row in matrix.component_plan(['k6'], [1, 2, 3, 4], True, len(loads), False, ('11',)) if row['tier'] == '11']
            return [dict(row, qualified=True, summary_count=1,
                         host_load=dict(start=dict(kvmhost=dict(loadavg=[ld, 0, 0], cpus=14)), end=dict(kvmhost=dict(loadavg=[ld, 0, 0], cpus=14))),
                         summary=dict(probes=dict(records=[dict(measurement=dict(probe='wakelat_prof', n=shape[2], p50_us=shape[0], waker_gaps=shape[1]))])))
                    for row, ld in zip(plan, loads)]
        # every row above the host's 14 cores: nothing measurable -> fail closed (a high-load run is neither a pass nor a fail of the blob)
        over = matrix.k6_group_results(rows_at([19.0] * 6), 6)['11']
        self.assertFalse(over['qualified']); self.assertTrue(over['wakelat_unmeasurable']); self.assertEqual((over['wakelat_measurable_rows'], over['host_load_median']), (0, 19.0))
        # the unmeasurable rows are not judged: 4 of 6 measurable and good, 2 heavily loaded and bad -> passes (the 2 loaded rows carry the high-load numbers)
        mixed = rows_at([9.0, 9.5, 10.0, 11.0, 19.0, 21.0])
        for row in mixed[:4]:
            row['summary']['probes']['records'][0]['measurement'].update(n=1490, p50_us=17, waker_gaps=70)
        ok = matrix.k6_group_results(mixed, 6)['11']
        self.assertTrue(ok['qualified'] and ok['wakelat_measurable_rows'] == 4 and not ok['wakelat_unmeasurable'], ok)
        # measurable rows that ARE bad still fail
        bad = matrix.k6_group_results(rows_at([9.0, 9.5, 10.0, 11.0, 12.0, 13.0]), 6)['11']
        self.assertFalse(bad['qualified'] or bad['wakelat_group_ok'])
        # the load sample carries its own CPU count (a 4-core host at load 5 is oversubscribed)
        small = rows_at([5.0] * 6)
        for row in small:
            for key in ('start', 'end'):
                row['host_load'][key]['kvmhost']['cpus'] = 4
        self.assertTrue(matrix.k6_group_results(small, 6)['11']['wakelat_unmeasurable'])
        self.assertFalse(matrix.row_measurable(dict(host_load=dict(start=dict(kvmhost=dict(loadavg=[14.1, 0, 0], cpus=14)), end=dict(kvmhost=dict(loadavg=[14.1, 0, 0], cpus=14))))))
        self.assertTrue(matrix.row_measurable(dict(host_load=dict(start=dict(kvmhost=dict(loadavg=[14.0, 0, 0], cpus=14)), end=dict(kvmhost=dict(loadavg=[14.0, 0, 0], cpus=14))))))
        self.assertTrue(matrix.row_measurable(dict(id='no-load-record')))      # older results / plan dicts keep the absolute gates as before

    def test_k6_control_rows_are_planned_only_with_a_reference(self):
        base = matrix.component_plan(['k6'], [1, 2], True, 3, False, ('11',), 0)
        ctl = matrix.component_plan(['k6'], [1, 2], True, 3, False, ('11',), 0, True)
        self.assertEqual(len([r for r in ctl if r['component'] == 'k6']), 2 * len([r for r in base if r['component'] == 'k6']))      # one control after every candidate row
        self.assertTrue(all(r['variant'] == 'core' for r in base))
        self.assertEqual({r['variant'] for r in ctl if r.get('control')}, {'core-ref'})
        self.assertEqual({r['blob_qualification'] for r in ctl if r.get('control')}, {'reference'})

    def test_reference_source_is_the_reference_commits_loader_and_control_rows_use_it(self):
        """A control row must kldload the loader of the commit the REFERENCE blob was built from: freeze_reference_source archives exactly that commit's kmod/lkl_loader + tools/lklctl, and
        only core-ref rows carry --source-tree (candidate rows keep the matrix source's loader)."""
        import subprocess
        with tempfile.TemporaryDirectory() as tmp:
            repo = Path(tmp) / 'repo'
            (repo / 'kmod/lkl_loader').mkdir(parents=True)
            (repo / 'tools/lklctl').mkdir(parents=True)
            (repo / 'unrelated').mkdir()
            run = lambda *a: subprocess.run(['git', '-c', 'user.name=t', '-c', 'user.email=t@t', *a], cwd=repo, check=True, capture_output=True, text=True).stdout.strip()
            run('init', '-q')
            (repo / 'kmod/lkl_loader/lkl_tables.c').write_text('reference loader\n')
            (repo / 'tools/lklctl/lklctl.c').write_text('reference ctl\n')
            (repo / 'unrelated/file').write_text('x\n')
            run('add', '-A')
            run('commit', '-q', '-m', 'reference')
            reference = run('rev-parse', 'HEAD')
            (repo / 'kmod/lkl_loader/lkl_tables.c').write_text('candidate loader, newer ABI\n')
            run('commit', '-q', '-a', '-m', 'candidate')
            target = Path(tmp) / 'core-ref'
            target.mkdir()
            commit, listing = matrix.freeze_reference_source(repo, reference[:12], target)
            self.assertEqual(commit, reference)
            self.assertEqual((target / 'source/kmod/lkl_loader/lkl_tables.c').read_text(), 'reference loader\n')      # not the newer candidate loader
            self.assertEqual((target / 'source/tools/lklctl/lklctl.c').read_text(), 'reference ctl\n')
            self.assertFalse((target / 'source/unrelated').exists())
            self.assertEqual(len(listing), 64)
            again = Path(tmp) / 'again'
            again.mkdir()
            self.assertEqual(matrix.freeze_reference_source(repo, reference, again), (commit, listing))               # deterministic
            with self.assertRaises(Exception):
                (repo / 'tools/lklctl/lklctl.c').unlink()
                (repo / 'kmod/lkl_loader/lkl_tables.c').unlink()
                run('add', '-A')
                run('commit', '-q', '-m', 'drop')
                gone = Path(tmp) / 'gone'
                gone.mkdir()
                matrix.freeze_reference_source(repo, 'HEAD', gone)                                                    # a commit without the loader refuses
            with self.assertRaises(ValueError):
                matrix.run(SimpleNamespace(driver_sha='HEAD', blob_pair=Path('/p'), pair_name='n', slots=['1'], host='kvmhost', component_timeout=30, execute=False, dry_run=True,
                                           include_k6=True, output=None, k6_reference_pair=None, k6_reference_source='abc'), repo)         # a source commit without the reference pair is refused
        rows = matrix.component_plan(['k6'], [1], True, 1, False, ('11',), 0, True)
        for row in rows:
            if row['variant'] == 'core-ref':
                row['source_tree'] = matrix.REFERENCE_SOURCE_TREE
        for row in rows:
            command = matrix.driver_command(row, Path('/src'), Path('/led.jsonl'), 'run-1')
            if row['variant'] == 'core-ref':
                self.assertEqual(command[command.index('--source-tree') + 1], 'build/matrix-pair/core-ref/source')
                self.assertIn('/core-ref/lkl-core.bin', ' '.join(command))
            else:
                self.assertNotIn('--source-tree', command)

    def test_group_gate_requires_every_requested_row_and_summary(self):
        rows = [dict(row, qualified=True, summary_count=1)
                for row in matrix.component_plan(['k6'], [1, 2, 3, 4])]
        self.assertTrue(all(group['qualified'] for group in matrix.k6_group_results(rows).values()))
        rows[0]['qualified'] = False
        groups = matrix.k6_group_results(rows)
        self.assertFalse(groups['11']['qualified'])
        self.assertTrue(groups['14']['qualified'])
        rows[0]['qualified'] = True
        rows[0]['summary_count'] = 0
        self.assertFalse(matrix.k6_group_results(rows)['11']['qualified'])
        self.assertFalse(matrix.k6_group_results(rows[1:])['11']['qualified'])
        rows[0]['summary_count'] = 1
        rows[0]['dead_detected'] = True
        self.assertFalse(matrix.k6_group_results(rows)['11']['qualified'])

    def test_diagnostic_failure_is_banked_and_does_not_prevent_reset(self):
        result = self.exercise(1, unqualified=True, capture_error=True)
        self.assertFalse(result['qualified'])
        self.assertFalse(result['failure_capture']['ok'])
        self.assertEqual(result['failure_capture']['exit_status'], None)
        self.assertIn('SIMULATED diagnostic transport failure', result['failure_capture']['error'])


    def test_dead_summary_cannot_be_hidden_by_zero_exit_and_qualified_flag(self):
        result = self.exercise(1, dead=True)
        self.assertTrue(result['dead_detected'])
        self.assertFalse(result['qualified'])

    def test_full_dual_blob_plan_has_thirty_independent_eleven_runs(self):
        rows = matrix.component_plan(matrix.BASE_COMPONENTS, [1, 2, 3, 4, 5, 6], True, 30, True)
        self.assertEqual(len(rows), 74)  # + K0-pagecache on 14 and 11
        self.assertEqual(len({row['id'] for row in rows}), 74)
        indexed = {row['id']: row for row in rows}
        for tier in ('11', '14'):
            for component in ('k0', 'k1', 'k2', 'k3', 'k4', 'k5-tty-pty', 'k5-socket', 'k5-rfb', 'k5-network-package'):
                self.assertEqual(indexed[component + '-' + tier]['variant'], 'core-test')
                self.assertEqual(indexed[component + '-production-' + tier]['variant'], 'core')
        self.assertEqual(indexed['k0-production-14m']['variant'], 'core')
        self.assertEqual(indexed['k1-production-14m']['variant'], 'core')
        self.assertEqual(len([row for row in rows if row['component'] == 'k6' and row['tier'] == '11']), 30)
        self.assertEqual(len([row for row in rows if row['component'] == 'k6' and row['tier'] == '14']), 2)
        self.assertTrue(all(row['runs'] == 1 for row in rows if row['component'] == 'k6'))


class RecoveredQmpQuitTests(unittest.TestCase):
    """Matrix #6 k6-14-r1: a reset whose QMP quit went unanswered but which stopped the VM and reset the overlay is a warning, not a failed row."""

    @staticmethod
    def reset_record(**overrides):
        record = {'command': 'reset', 'exit_status': 0, 'timed_out': False, 'overlay_reset': True, 'slot': 4,
                  'shutdown': {'exit_status': 0, 'timed_out': False, 'stopped': True, 'escalated': False,
                               'phases': [{'operation': 'qmp_quit', 'socket': '/x/qmp-debug.sock', 'returned': False, 'error': 'timed out', 'timed_out': True}]}}
        record.update(overrides)
        return record

    def test_recovered_quit_is_a_warning(self):
        records = [self.reset_record()]
        self.assertTrue(matrix.has_flag(records, 'timed_out'))             # the scan that failed the row
        self.assertEqual(matrix.mark_recovered_qmp_quit(records), 1)
        self.assertFalse(matrix.has_flag(records, 'timed_out'))
        self.assertTrue(records[0]['shutdown']['phases'][0]['timed_out_recovered'])

    def test_failures_still_fail(self):
        for overrides in (dict(timed_out=True), dict(overlay_reset=False), dict(exit_status=1)):
            records = [self.reset_record(**overrides)]
            self.assertEqual(matrix.mark_recovered_qmp_quit(records), 0, overrides)
            self.assertTrue(matrix.has_flag(records, 'timed_out'), overrides)
        records = [self.reset_record()]
        records[0]['shutdown']['stopped'] = False
        self.assertEqual(matrix.mark_recovered_qmp_quit(records), 0)
        records = [self.reset_record()]
        records[0]['shutdown']['timed_out'] = True
        self.assertEqual(matrix.mark_recovered_qmp_quit(records), 0)
        records = [self.reset_record()]
        records[0]['shutdown']['phases'].append({'operation': 'sigterm', 'timed_out': True})
        self.assertEqual(matrix.mark_recovered_qmp_quit(records), 1)       # only the QMP quit phase is excused
        self.assertTrue(matrix.has_flag(records, 'timed_out'))

    def test_control_reports_the_warning(self):
        text = json.dumps(self.reset_record()) + '\n'

        def fake_run(command, *, cwd, timeout, log, env):
            Path(log).write_text(text)
            return {'exit_status': 0, 'timed_out': False, 'log': str(log)}
        with tempfile.TemporaryDirectory() as directory, patch.object(matrix, 'run_process', fake_run):
            backend = matrix.NativeBackend.__new__(matrix.NativeBackend)
            backend.args = SimpleNamespace(host='kvmhost')
            backend.environment = {}
            observed = backend.control(Path(directory), {'slot': 4}, 'reset', [], Path(directory), 0)
        self.assertTrue(observed['ok'])
        self.assertEqual(observed['warnings'], ['qmp_quit_timeout_recovered'])


class CrossCpuPairTests(unittest.TestCase):
    """Matrix #9 11.0: the paired waker-gaps ratio was 1.68 (limit 1.5) while wake latency improved 2.3-3.7x.  Cause: the reference blob predates real affinity (fbe2bcdb: sched_setaffinity was a
    no-op, getcpu always 0), so wakelat_prof's same-CPU phase never co-located the two threads on the reference; with real affinity the woken waiter preempts the waker and the waker's gap count
    measures the waiter's occupancy of the CPU.  The fixture now also runs a CROSS-CPU phase (waker CPU 0, waiter CPU 1: placed identically by both blobs); the paired gaps ratio is gated on it
    (same 1.5 limit), the same-CPU phase keeps gating p50, its gap ratio and percentiles are KPI only."""

    @staticmethod
    def rows(cand, ref):
        """cand/ref: (p50, same-CPU gaps, n, x_gaps or None) per repeat."""
        base = K6MatrixTests('test_paired_control_gate')._paired([c[:3] for c in cand], [r[:3] for r in ref], load=(10.0, 10.0))
        for row in base:
            source = (ref if row.get('control') else cand)[row['repeat'] - 1]
            measurement = row['summary']['probes']['records'][0]['measurement']
            if source[3] is not None:
                measurement.update(x_cpus=2, x_pinned=0 if row.get('control') else 1, x_n=source[2], x_waker_gaps=source[3], x_p50_us=14)
        return base

    def test_gaps_ratio_is_judged_on_the_cross_cpu_phase(self):
        # the matrix #9 11.0 shape: same-CPU gaps 96 vs 46 (ratio ~2.5), cross-CPU gaps at parity -> qualifies; the same-CPU ratio is reported, not gated
        group = matrix.k6_group_results(self.rows([(6, 96, 1499, 40)] * 5, [(14, 46, 1500, 42)] * 5), 5)['11']
        self.assertTrue(group['qualified'] and group['wakelat_pair_ok'], group)
        pair = group['wakelat_pair']
        self.assertEqual(pair['gaps_basis'], ['cross-cpu'])
        self.assertEqual(pair['cross_gaps_median'], dict(cand=40, ref=42))                 # reported next to the gate for the KPI
        self.assertAlmostEqual(pair['gaps_ratio_median'], 50 / 52)
        self.assertGreater(pair['same_cpu_gaps_ratio_median'], 1.5)
        # a real regression in the cross-CPU placement (2x) still fails at the same 1.5 limit
        group = matrix.k6_group_results(self.rows([(6, 96, 1499, 120)] * 5, [(14, 46, 1500, 50)] * 5), 5)['11']
        self.assertFalse(group['wakelat_pair_ok'] or group['qualified'], group)
        self.assertAlmostEqual(group['wakelat_pair']['gaps_ratio_median'], 130 / 60)
        # exactly the limit passes: (cand + 10) / (ref + 10) = 1.5
        self.assertTrue(matrix.k6_group_results(self.rows([(6, 96, 1499, 140)] * 5, [(14, 46, 1500, 90)] * 5), 5)['11']['wakelat_pair_ok'])
        self.assertFalse(matrix.k6_group_results(self.rows([(6, 96, 1499, 160)] * 5, [(14, 46, 1500, 90)] * 5), 5)['11']['wakelat_pair_ok'])
        # p50 stays gated on the same-CPU phase: a slower same-CPU wake fails by ratio even with cross-CPU parity
        group = matrix.k6_group_results(self.rows([(20, 96, 1499, 40)] * 5, [(14, 46, 1500, 42)] * 5), 5)['11']
        self.assertFalse(group['wakelat_pair_ok'], group)

    def test_without_a_cross_cpu_phase_the_same_cpu_gaps_are_used(self):
        # an older record shape (matrix #9 and before): neither row has the phase, the same-CPU ratio decides as before
        ok = matrix.k6_group_results(self.rows([(15, 60, 1490, None)] * 5, [(15, 60, 1490, None)] * 5), 5)['11']
        self.assertTrue(ok['wakelat_pair_ok'] and ok['wakelat_pair']['gaps_basis'] == ['same-cpu'], ok)
        bad = matrix.k6_group_results(self.rows([(15, 400, 1490, None)] * 5, [(15, 60, 1490, None)] * 5), 5)['11']
        self.assertFalse(bad['wakelat_pair_ok'])

    def test_a_pair_where_only_one_side_has_the_cross_cpu_phase_cannot_judge(self):
        cand = [(6, 96, 1499, 40)] * 5
        ref = [(14, 46, 1500, None)] * 5
        group = matrix.k6_group_results(self.rows(cand, ref), 5)['11']
        self.assertIs(group['wakelat_pair_ok'], False)                  # fail closed: neither a pass nor a quiet fallback
        self.assertIs(group['wakelat_pair'].get('complete'), False)
        self.assertIs(group['qualified'], False)

    def test_a_tier_mixing_cross_cpu_and_same_cpu_pairs_cannot_be_judged_by_one_median(self):
        rows = self.rows([(6, 96, 1499, 40)] * 5, [(14, 46, 1500, 42)] * 5)
        for row in rows:                                                  # repeat 3: neither side has the phase (an older record shape inside one tier)
            if row['repeat'] == 3:
                for key in ('x_cpus', 'x_pinned', 'x_n', 'x_waker_gaps', 'x_p50_us'):
                    row['summary']['probes']['records'][0]['measurement'].pop(key)
        group = matrix.k6_group_results(rows, 5)['11']
        self.assertIs(group['wakelat_pair'].get('complete'), False)
        self.assertIs(group['qualified'], False)

    def test_a_control_whose_cross_cpu_phase_measured_too_few_samples_is_not_a_baseline(self):
        rows = self.rows([(6, 96, 1499, 40)] * 5, [(14, 46, 1500, 42)] * 5)
        control = [r for r in rows if r.get('control')][0]
        record = control['summary']['probes']['records'][0]
        record['probe'], record['passed'] = 'wakelat_prof', True
        control['summary'] = dict(commands_passed=True, evidence_passed=True, probes_run=True, dead_detected=False, stall_abort=False, budget_exceeded=False,
                                  probes=dict(records=[record], passed=True))
        control['summary_count'] = 1
        self.assertTrue(matrix.control_valid(control))
        control['summary']['probes']['records'][0]['measurement']['x_n'] = 299
        self.assertFalse(matrix.control_valid(control))


class SlowValidControlTests(unittest.TestCase):
    """Matrix #8 k6-11-c2: the reference blob's wakelat_prof p50 was 116 us under kvmhost load 16, so the DRIVER failed the control row on its per-row 40 us limit.  A control is the load baseline:
    judged on validity only (it completed and measured), never on the absolute limits; the paired candidate is then judged by ratio, and a control row's own `qualified` never fails the run."""

    @staticmethod
    def valid_summary(row, **overrides):
        record = row['summary']['probes']['records'][0]
        record['probe'] = 'wakelat_prof'
        record['passed'] = False                                      # the per-row limit failed it
        summary = dict(commands_passed=True, evidence_passed=True, probes_run=True, dead_detected=False, stall_abort=False, budget_exceeded=False,
                       probes=dict(records=[dict(probe='getppid', passed=True), record], passed=False))
        summary.update(overrides)
        row['summary'] = summary
        return row

    def rows(self, cand, ref, slow_repeats=(2,)):
        base = K6MatrixTests('test_paired_control_gate')._paired(cand, ref)
        for row in base:
            if row.get('control') and row['repeat'] in slow_repeats:
                row['qualified'] = False                              # failed by the driver on the latency limit
                row['exit_status'] = 4
                self.valid_summary(row)
        return base

    def test_slow_valid_control_is_the_baseline_and_the_pair_is_judged_by_ratio(self):
        cand = [(9, 300, 1499)] * 5
        ref = [(24, 250, 1400), (116, 1453, 1237)] + [(24, 250, 1400)] * 3
        group = matrix.k6_group_results(self.rows(cand, ref), 5)['11']
        self.assertTrue(group['qualified'], group)
        self.assertEqual((group['control_failures'], group['control_slow_valid'], group['uncontrolled_rows']), ([], ['k6-11-c2'], []))
        self.assertEqual(group['wakelat_evidence_rows'], 5)           # nothing was thrown away
        pair2 = [r for r in group['wakelat_pair']['ratios'] if r['repeat'] == 2][0]
        self.assertAlmostEqual(pair2['p50_ratio'], 9 / 116)
        # a candidate that is worse than a slow-but-valid reference still fails by ratio (not excused by the slow baseline)
        worse = [(140, 1700, 1100)] * 5
        group = matrix.k6_group_results(self.rows(worse, [(116, 1453, 1237)] * 5, slow_repeats=(1, 2, 3, 4, 5)), 5)['11']
        self.assertFalse(group['qualified'] and group['wakelat_pair_ok'], group)
        self.assertEqual(group['control_slow_valid'], [f'k6-11-c{i}' for i in range(1, 6)])

    def test_invalid_controls_fall_back_to_the_absolute_limits(self):
        cand = [(9, 300, 1499)] * 5
        ref = [(24, 250, 1400)] * 5
        mutations = dict(
            dead=lambda r: r.update(dead_detected=True), timeout=lambda r: r.update(timed_out=True), panic=lambda r: r.update(panic_detected=True),
            two_summaries=lambda r: r.update(summary_count=2),
            stall=lambda r: r['summary'].update(stall_abort=True), budget=lambda r: r['summary'].update(budget_exceeded=True),
            commands=lambda r: r['summary'].update(commands_passed=False), evidence=lambda r: r['summary'].update(evidence_passed=False),
            probes_not_run=lambda r: r['summary'].update(probes_run=False),
            other_probe=lambda r: r['summary']['probes']['records'][0].update(passed=False),
            too_few_samples=lambda r: r['summary']['probes']['records'][1]['measurement'].update(n=299),
            no_measurement=lambda r: r['summary']['probes']['records'][1].pop('measurement'),
            no_summary=lambda r: r.pop('summary'))
        for name, mutate in mutations.items():
            rows = self.rows(cand, ref, slow_repeats=(2,))
            control = [r for r in rows if r.get('control') and r['repeat'] == 2][0]
            mutate(control)
            group = matrix.k6_group_results(rows, 5)['11']
            self.assertEqual(group['control_failures'], ['k6-11-c2'], name)
            self.assertEqual(group['uncontrolled_rows'], ['k6-11-r2'], name)
            self.assertEqual(group['control_slow_valid'], [], name)
        # 300 samples is enough
        rows = self.rows(cand, ref)
        [r for r in rows if r.get('control') and r['repeat'] == 2][0]['summary']['probes']['records'][1]['measurement'].update(n=300)
        self.assertEqual(matrix.k6_group_results(rows, 5)['11']['control_failures'], [])

    def test_a_control_row_never_fails_the_run_but_a_candidate_row_does(self):
        rows = self.rows([(9, 300, 1499)] * 5, [(24, 250, 1400)] * 5, slow_repeats=(2,))
        self.assertTrue(matrix.candidates_passed(rows))
        self.assertTrue(any(not row['qualified'] for row in rows if row.get('control')))
        candidate = [r for r in rows if not r.get('control')][0]
        candidate['qualified'] = False
        self.assertFalse(matrix.candidates_passed(rows))


    def test_catastrophic_bimodal_and_off_window_controls_are_not_baselines(self):
        """CoreSkeleton's review: a stalled reference makes any candidate pass the ratio gates; a bimodal one gives a meaningless ratio; a control that ran at a very different host load measures the load."""
        cand = [(9, 300, 1499)] * 5
        ref = [(24, 250, 1400)] * 5
        # p50 1 ms is the cap: 1000 us is still a slow-but-valid baseline, 1001 us is stalled
        for p50, valid in ((1000, True), (1001, False)):
            rows = self.rows(cand, ref)
            control = [r for r in rows if r.get('control') and r['repeat'] == 2][0]
            control['summary']['probes']['records'][1]['measurement'].update(p50_us=p50)
            control['qualified'] = False
            group = matrix.k6_group_results(rows, 5)['11']
            self.assertEqual('k6-11-c2' in group['control_failures'], not valid, (p50, group['control_failures']))
        # bimodal: p90 more than 8x the p50
        rows = self.rows(cand, ref, slow_repeats=(2,))
        measurement = [r for r in rows if r.get('control') and r['repeat'] == 2][0]['summary']['probes']['records'][1]['measurement']
        measurement.update(p50_us=50, p90_us=401)
        self.assertEqual(matrix.k6_group_results(rows, 5)['11']['control_failures'], ['k6-11-c2'])
        measurement.update(p90_us=400)
        self.assertEqual(matrix.k6_group_results(rows, 5)['11']['control_failures'], [])
        # load window: the pair's loads more than 3x apart (the candidate at 5, its control at 16) is uncontrolled and reported, the control itself stays valid
        rows = self.rows(cand, ref, slow_repeats=())
        for row in rows:
            if row['repeat'] == 3:
                ld = 16.0 if row.get('control') else 5.0
                row['host_load'] = dict(start=dict(kvmhost=dict(loadavg=[ld, 0, 0], cpus=14)), end=dict(kvmhost=dict(loadavg=[ld, 0, 0], cpus=14)))
        group = matrix.k6_group_results(rows, 5)['11']
        self.assertEqual((group['control_off_window'], group['uncontrolled_rows'], group['control_failures']), (['k6-11-c3'], ['k6-11-r3'], []))
        for row in rows:                                               # exactly 3x is inside the window
            if row['repeat'] == 3 and row.get('control'):
                row['host_load'] = dict(start=dict(kvmhost=dict(loadavg=[15.0, 0, 0], cpus=14)), end=dict(kvmhost=dict(loadavg=[15.0, 0, 0], cpus=14)))
        self.assertEqual(matrix.k6_group_results(rows, 5)['11']['control_off_window'], [])

    def test_a_catastrophic_candidate_is_not_parity_with_an_equally_bad_reference(self):
        bad = [(1500, 300, 1499)] * 5
        group = matrix.k6_group_results(self.rows(bad, [(900, 250, 1400)] * 5, slow_repeats=(1, 2, 3, 4, 5)), 5)['11']
        self.assertFalse(group['wakelat_pair_ok'], group)
        self.assertFalse(group['qualified'])


if __name__ == '__main__':
    unittest.main()
