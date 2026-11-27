#!/usr/bin/env python3
"""Host-only K6 scheduling tests using callbacks, never a driver or VM."""

from collections import Counter
import threading
import unittest

from k6_parallel import dispatch, parallel_rows


class ParallelRowsTests(unittest.TestCase):
    def test_seven_single_run_rows_in_tier_order(self):
        rows = parallel_rows([1, 2, 3, 4])
        expected = [(tier, repeat) for tier, count in (('11', 5), ('14', 2))
                    for repeat in range(1, count + 1)]
        self.assertEqual(len(rows), 7)
        self.assertEqual(len({row['id'] for row in rows}), 7)
        for index, (row, (tier, repeat)) in enumerate(zip(rows, expected)):
            self.assertEqual(row, dict(id=f'k6-{tier}-r{repeat}', component='k6',
                                      tier=tier, phase=3, variant='core', runs=1,
                                      repeat=repeat, group=f'k6-{tier}',
                                      wall_timeout_seconds=900, slot=index % 4 + 1))

    def test_stock_110_rows_follow_11_4_and_precede_14_4(self):
        rows = parallel_rows([1, 4, 6], runs_11=2, runs_14=1, runs_110=3)
        self.assertEqual([row['id'] for row in rows],
                         ['k6-11-r1', 'k6-11-r2', 'k6-11.0-r1', 'k6-11.0-r2', 'k6-11.0-r3', 'k6-14-r1'])
        self.assertEqual({row['tier'] for row in rows if row['group'] == 'k6-11.0'}, {'11.0'})
        self.assertEqual(len({row['id'] for row in rows}), 6)
        self.assertEqual([row['slot'] for row in rows], [1, 4, 6, 1, 4, 6])
        self.assertEqual([row['id'] for row in parallel_rows([1], runs_11=1, runs_14=1)], ['k6-11-r1', 'k6-14-r1'])  # 11.0 absent by default

    def test_repeat_counts_do_not_change_single_run_metadata(self):
        rows = parallel_rows([3, 4], runs_11=2, runs_14=1)
        self.assertEqual([row['id'] for row in rows],
                         ['k6-11-r1', 'k6-11-r2', 'k6-14-r1'])
        self.assertEqual([row['slot'] for row in rows], [3, 4, 3])
        self.assertEqual([row['runs'] for row in rows], [1, 1, 1])
        self.assertEqual([row['wall_timeout_seconds'] for row in rows], [900] * 3)


class DispatchTests(unittest.TestCase):
    def exercise_waves(self, slots, width):
        rows = parallel_rows(slots)
        positions = {row['id']: index for index, row in enumerate(rows)}
        barriers = [threading.Barrier(min(width, len(rows) - start))
                    for start in range(0, len(rows), width)]
        lock = threading.Lock()
        active_slots = set()
        calls = Counter()
        returned = {}
        results = []
        callback_threads = []
        peak = 0
        caller = threading.get_ident()

        def execute(row):
            nonlocal peak
            with lock:
                self.assertNotIn(row['slot'], active_slots)
                active_slots.add(row['slot'])
                calls[row['id']] += 1
                peak = max(peak, len(active_slots))
            try:
                # A serialized dispatcher cannot cross the first barrier.
                barriers[positions[row['id']] // width].wait(timeout=5)
                result = dict(row, exit_status=0, qualified=True)
                with lock:
                    returned[row['id']] = result
                return result
            finally:
                with lock:
                    active_slots.remove(row['slot'])

        def on_result(result):
            callback_threads.append(threading.get_ident())
            results.append(result)

        metadata = dispatch(rows, slots, execute, on_result)
        self.assertEqual(metadata, dict(max_concurrency=width,
                                        slots_used=list(slots)[:width], row_count=7))
        self.assertEqual(peak, width)
        self.assertFalse(active_slots)
        self.assertEqual(calls, Counter({row['id']: 1 for row in rows}))
        self.assertEqual(len(results), 7)
        self.assertEqual(callback_threads, [caller] * 7)
        self.assertTrue(all(result['qualified'] for result in results))
        for result in results:
            self.assertIs(result, returned[result['id']])
        return rows

    def test_four_slots_execute_seven_rows_in_two_waves(self):
        self.exercise_waves([1, 2, 3, 4], 4)

    def test_worker_pool_is_capped_at_six(self):
        rows = self.exercise_waves(list(range(1, 8)), 6)
        self.assertNotIn(7, [row['slot'] for row in rows])

    def test_late_explicit_admission_starts_slots_five_and_six(self):
        rows = parallel_rows([1, 2, 3, 4])
        positions = {row['id']: index for index, row in enumerate(rows)}
        barrier = threading.Barrier(6)
        initial_started = threading.Event()
        lock = threading.Lock()
        active_slots = set()
        calls = Counter()
        results = []
        callback_threads = []
        caller = threading.get_ident()
        peak = 0

        def execute(row):
            nonlocal peak
            with lock:
                self.assertNotIn(row['slot'], active_slots)
                active_slots.add(row['slot'])
                calls[row['id']] += 1
                peak = max(peak, len(active_slots))
                if {1, 2, 3, 4}.issubset(active_slots):
                    initial_started.set()
            try:
                if positions[row['id']] < 6:
                    barrier.wait(timeout=5)
                return dict(row, exit_status=0, qualified=True)
            finally:
                with lock:
                    active_slots.remove(row['slot'])

        def extra_slots():
            callback_threads.append(threading.get_ident())
            # The initial workers must start without waiting for admission.
            return [4, 5, 5, 6] if initial_started.is_set() else []

        metadata = dispatch(rows, [1, 2, 3, 4], execute, results.append, extra_slots)
        self.assertEqual(metadata, dict(max_concurrency=6,
                                        slots_used=[1, 2, 3, 4, 5, 6], row_count=7))
        self.assertEqual(peak, 6)
        self.assertFalse(active_slots)
        self.assertEqual(calls, Counter({row['id']: 1 for row in rows}))
        self.assertEqual(len(results), 7)
        self.assertTrue(all(result['qualified'] for result in results))
        self.assertEqual(rows[4]['slot'], 5)
        self.assertEqual(rows[5]['slot'], 6)
        self.assertTrue(callback_threads)
        self.assertTrue(all(thread == caller for thread in callback_threads))

    def test_execute_exceptions_are_failed_results_without_retries(self):
        rows = parallel_rows([1, 2, 3, 4])
        calls = Counter()
        lock = threading.Lock()
        results = []
        failures = {'k6-11-r1': RuntimeError('first failed'),
                    'k6-14-r1': ValueError('later failed')}

        def execute(row):
            with lock:
                calls[row['id']] += 1
            if row['id'] in failures:
                raise failures[row['id']]
            return dict(row, exit_status=0, qualified=True)

        metadata = dispatch(rows, [1, 2, 3, 4], execute, results.append)
        self.assertEqual(metadata['row_count'], 7)
        self.assertEqual(calls, Counter({row['id']: 1 for row in rows}))
        self.assertEqual(len(results), 7)
        by_id = {result['id']: result for result in results}
        self.assertEqual(len(by_id), 7)
        for row in rows:
            result = by_id[row['id']]
            if row['id'] in failures:
                self.assertEqual(result, dict(row, exit_status=None, qualified=False,
                    error=f'{type(failures[row["id"]]).__name__}: {failures[row["id"]]}'))
            else:
                self.assertTrue(result['qualified'])
                self.assertEqual(result['exit_status'], 0)

    def test_caller_retains_every_result_for_strict_group_gate(self):
        rows = parallel_rows([1, 2, 3, 4])
        results = []

        def execute(row):
            return dict(row, exit_status=0, qualified=row['id'] != 'k6-11-r1')

        dispatch(rows, [1, 2, 3, 4], execute, results.append)
        groups = {name: [result for result in results if result['group'] == name]
                  for name in ('k6-11', 'k6-14')}
        self.assertEqual({name: len(group) for name, group in groups.items()},
                         {'k6-11': 5, 'k6-14': 2})
        qualified = {name: all(result['qualified'] is True for result in group)
                     for name, group in groups.items()}
        self.assertEqual(qualified, {'k6-11': False, 'k6-14': True})
        self.assertFalse(all(qualified.values()))


if __name__ == '__main__':
    unittest.main()
