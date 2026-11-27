#!/usr/bin/env python3
"""Synthetic wire-format/attribution tests; no workload execution or measured results."""

import copy
import json
from pathlib import Path
import tempfile
import unittest

import profile_budget as profile


def window(seq=1, endpoint='7:8', wall=10_000_000_000):
    return {'event': 'profile_window', 'run': 'synthetic', 'stream': 'ledger',
            'endpoint': endpoint, 'window': seq, 'seq': seq, 'part': 0, 'parts': 1,
            'start_ns': (seq - 1) * wall, 'end_ns': seq * wall, 'wall_ns': wall,
            'state_ns': {'R_cpu': wall * .4, 'R_off': 0, 'Q': 0, 'S': wall * .6, 'K': 0, 'Z': 0},
            'phases': [{'event': 1, 'phase': 4, 'ns': wall * .6, 'held_ns': wall * .6}],
            'requests': [], 'syscalls': [{'nr': 39, 'count': 10, 'service_ns': wall * .6}],
            'event_ns': {}, 'metrics': {'guard_pairs': 0, 'faults': 0},
            'cpu': {'wall_ns': wall, 'busy_ns': wall * .6, 'held_ns': wall * .6,
                    'idle_ns': wall * .4, 'blame': []},
            'sampler': {'total': 10000, 'counts': {'R_cpu': 4000, 'R_off': 0, 'Q': 0,
                                                'S': 6000, 'K': 0, 'Z': 0},
                        'busy_phase': [6000 if i == 4 else 0 for i in range(len(profile.PHASES))]},
            'clocks': {'ps5log_start_ms': (seq - 1) * wall / 1e6,
                       'ps5log_end_ms': seq * wall / 1e6,
                       'uptime_start_s': (seq - 1) * wall / 1e9,
                       'uptime_end_s': seq * wall / 1e9}}


def unit(name, case, value, **extra):
    return {'type': 'profile_unit', 'unit': name, 'case': case,
            'platform': 'PS5', 'sample_ns': value, **extra}


def calibration():
    return [unit('U2', 'mixed_load', 3_000_000), unit('U5', 'anon_first_touch', 100_000)]


def full_campaign():
    rows = [window(wall=90_000_000_000), *calibration(),
            {'type': 'profile_overhead', 'case': 'synthetic', 'baseline_ns': 100, 'profiled_ns': 100}]
    for name in ('busybox', 'generator90', 'ubuntu_freeze'):
        for edge, stamp in (('start', 0), ('end', 90_000_000_000)):
            rows.append({'type': 'profile_anchor', 'run': 'synthetic', 'name': name,
                         'edge': edge, 'timestamp_ns': stamp, 'requested_s': 90})
    return rows


class WireTests(unittest.TestCase):
    def test_ps5_prefix_and_source(self):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / 'log'
            path.write_text('[12345 ms] lklfb-profile: RUNTIME ' + json.dumps(window()) + '\n')
            records, issues, _ = profile.parse_logs([path])
            self.assertEqual(issues, [])
            self.assertEqual(records[0]['_ps5log_ms'], 12345)
            self.assertEqual(records[0]['_source']['line'], 1)
            self.assertTrue(profile.analyze(records)['windows'][0]['accepted'])

    def test_multipart_same_sequence_sparse_arrays(self):
        first = window()
        first['parts'] = 3
        second = {key: first[key] for key in ('event', 'run', 'stream', 'endpoint', 'window', 'seq', 'parts')}
        second.update(part=1, phases=[{'event': 1, 'phase': 3, 'ns': 1}])
        third = {**second, 'part': 2, 'phases': [], 'requests': [{'op': 2, 'count': 1}]}
        first['phases'][0]['ns'] -= 1
        result = profile.analyze([first, second, third])['windows'][0]
        self.assertTrue(result['accepted'], result['rejected'])
        self.assertEqual(len(result['phases']), 2)
        self.assertEqual(result['requests'][0]['op'], 2)
        self.assertEqual(result['sequences'], [1, 1, 1])

    def test_sequence_is_per_endpoint(self):
        result = profile.analyze([window(1, 'a'), window(1, 'b'), window(2, 'a'), window(2, 'b')])
        self.assertTrue(all(w['accepted'] for w in result['windows']))

    def test_gap_rejects_both_neighbor_windows(self):
        report = profile.analyze([window(1), window(3), window(4)])
        self.assertEqual([w['accepted'] for w in report['windows']], [False, False, True])
        self.assertEqual(report['budget']['aggregate']['syscalls'], 10)
        self.assertEqual(report['closure']['integrity']['status'], 'fail')

    def test_duplicate_part_rejected(self):
        record = window()
        self.assertFalse(profile.analyze([record, copy.deepcopy(record)])['windows'][0]['accepted'])

    def test_missing_part_rejected(self):
        record = window()
        record['parts'] = 2
        self.assertIn('missing/duplicate/inconsistent parts', profile.analyze([record])['windows'][0]['rejected'])

    def test_inconsistent_sequence_across_parts(self):
        first = window()
        first['parts'] = 2
        second = {**first, 'part': 1, 'seq': 2}
        self.assertIn('inconsistent multipart sequence', profile.analyze([first, second])['windows'][0]['rejected'])

    def test_degraded_and_incomplete_are_not_valid_evidence(self):
        for flag in ('profile_degraded', 'incomplete'):
            with self.subTest(flag=flag):
                report = profile.analyze([{**window(), flag: True}])
                self.assertFalse(report['windows'][0]['accepted'])
                self.assertEqual(report['budget']['aggregate']['runnable_ns'], 0)

    def test_all_malformed_profile_lines_are_reported(self):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / 'log'
            path.write_text(json.dumps(window()) + '\nRUNTIME {"event":"profile_window",\n'
                            'RUNTIME {"event":"profile_window","wall_ns":NaN}\n')
            records, issues, _ = profile.parse_logs([path])
            self.assertEqual(len(issues), 2)
            self.assertFalse(profile.analyze(records, issues)['windows'][0]['accepted'])

    def test_part_conflict_is_not_last_writer_wins(self):
        first = window()
        first['parts'] = 2
        second = {**first, 'part': 1, 'wall_ns': first['wall_ns'] + 1}
        self.assertTrue(any('conflicting part field: wall_ns' in r for r in profile.analyze([first, second])['windows'][0]['rejected']))

    def test_c1_failed_windows_excluded_but_failure_retained(self):
        record = window()
        record['state_ns']['S'] += 100_000_000
        report = profile.analyze([record])
        self.assertFalse(report['windows'][0]['accepted'])
        self.assertEqual(report['closure']['C1']['status'], 'fail')
        self.assertEqual(report['budget']['aggregate']['runnable_ns'], 0)


class RecoveryTests(unittest.TestCase):
    @staticmethod
    def runtime(payload, stamp=1, channel='profile'):
        return f'[{stamp} ms] {channel}: RUNTIME {payload}\n'

    def parse_text(self, text, repair=True):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / 'log'
            original = text.encode('utf-8')
            path.write_bytes(original)
            parsed = profile.parse_logs([path], repair_interleaved=repair)
            self.assertEqual(path.read_bytes(), original)
            return parsed

    def assert_provenance(self, records, original, expected):
        lines = original.splitlines(keepends=True)
        self.assertEqual(len(records), len(expected))
        coverage = {number: [] for number in range(1, len(lines) + 1)}
        for record, value in zip(records, expected):
            source = record['_source']
            reconstructed = b''.join(
                lines[span['line'] - 1].encode('utf-8')[span['byte_start']:span['byte_end']]
                for span in source['segments'])
            self.assertEqual(json.loads(reconstructed), value)
            self.assertEqual({key: record[key] for key in value}, value)
            for span in source['segments']:
                coverage[span['line']].extend(range(span['byte_start'], span['byte_end']))
        for number, line in enumerate(lines, 1):
            begin = len(line.split('RUNTIME ', 1)[0].encode('utf-8')) + len(b'RUNTIME ')
            end = len(line.rstrip('\r\n').encode('utf-8'))
            self.assertEqual(sorted(coverage[number]), list(range(begin, end)))
        self.assertEqual(records[0]['_recovery']['original_lines'], lines)

    def test_recovery_is_opt_in(self):
        outer = json.dumps(window())
        inner = json.dumps(unit('U2', 'mixed_load', 123))
        split = outer.index('"seq"') + 2
        text = self.runtime(outer[:split] + inner) + self.runtime(outer[split:], 2)
        records, issues, _ = self.parse_text(text, repair=False)
        self.assertEqual(len(issues), 1)
        self.assertFalse(any('_recovery' in record for record in records))
        records, issues, _ = self.parse_text(text)
        self.assertEqual(issues, [])
        self.assert_provenance(records, text, [window(), unit('U2', 'mixed_load', 123)])
        report = profile.analyze(records, issues)
        self.assertTrue(report['windows'][0]['accepted'])
        self.assertEqual(report['closure']['integrity']['status'], 'pass')
        self.assertEqual(len(report['closure']['integrity']['recoveries']), 1)
        self.assertIn('segments', report['windows'][0]['sources'][0])

    def test_string_key_nested_array_and_utf8_splits(self):
        outer = window()
        outer['endpoint'] = 'worker-é:thread'
        outer['sketches'] = [{'name': 'stall_pc', 'total': 1, 'capacity': 2,
                             'entries': [{'key': 42, 'weight': 1, 'error': 0}]}]
        text = json.dumps(outer, ensure_ascii=False)
        inner = unit('U2', 'braces } [ and escaped " quote', 17)
        for split in (text.index('é') + 1, text.index('"seq"') + 2,
                      text.index('"entries"') + 4, text.index('"weight"') + 3):
            with self.subTest(split=split):
                raw = self.runtime(text[:split] + json.dumps(inner)) + self.runtime(text[split:], 2)
                records, issues, _ = self.parse_text(raw)
                self.assertEqual(issues, [])
                self.assert_provenance(records, raw, [outer, inner])
                self.assertTrue(profile.analyze(records)['windows'][0]['accepted'])

    def test_repeated_profile_insertions_in_timeline(self):
        outer = {'event': 'process_timeline', 'path_hex': '2f746d70', 'live': False}
        text = json.dumps(outer)
        split = text.index('2f746d70')
        first, second, third = window(), window(2), window(3)
        raw = (self.runtime(text[:split] + json.dumps(first))
               + self.runtime(text[split:split + 4] + json.dumps(second), 2)
               + self.runtime(text[split + 4:split + 8] + json.dumps(third), 3)
               + self.runtime(text[split + 8:], 4))
        records, issues, _ = self.parse_text(raw)
        self.assertEqual(issues, [])
        self.assert_provenance(records, raw, [outer, first, second, third])
        self.assertEqual([r['_ps5log_ms'] for r in records], [1, 1, 2, 3])
        report = profile.analyze(records, issues)
        self.assertTrue(all(w['accepted'] for w in report['windows']))
        self.assertEqual(report['budget']['aggregate']['syscalls'], 30)

    def test_unknown_corruption_still_invalidates_file(self):
        outer = json.dumps(window())
        split = outer.index('"seq"') + 2
        raw = (self.runtime(outer[:split] + json.dumps(unit('U2', 'mixed_load', 1)))
               + self.runtime(outer[split:], 2)
               + self.runtime('{"event":"profile_window","unknown":', 3))
        records, issues, _ = self.parse_text(raw)
        self.assertEqual(len(issues), 1)
        report = profile.analyze(records, issues)
        self.assertEqual(report['closure']['integrity']['status'], 'fail')
        self.assertFalse(report['windows'][0]['accepted'])
        self.assertIn('malformed profile record in input; affected interval unknown',
                      report['windows'][0]['rejected'])
        self.assertEqual(report['budget']['aggregate']['syscalls'], 0)
        self.assertEqual(len(report['closure']['integrity']['recoveries']), 1)

    def test_failed_recovery_keeps_original_parser_behavior(self):
        outer = json.dumps(window())
        split = outer.index('"seq"') + 2
        inner = json.dumps(unit('U2', 'mixed_load', 1))
        first = self.runtime(outer[:split] + inner)
        last = self.runtime(outer[split:], 2)
        cases = {
            'missing continuation': first,
            'missing closing byte': first + self.runtime(outer[split:-1], 2),
            'partial nested record': self.runtime(outer[:split] + inner[:-1]) + last,
            'trailing nested junk': self.runtime(outer[:split] + inner + 'junk') + last,
            'trailing outer junk': first + self.runtime(outer[split:] + 'junk', 2),
            'different channel': first + self.runtime(outer[split:], 2, 'other'),
            'non-runtime continuation': first + outer[split:] + '\n',
            'missing final newline': first + last.rstrip('\n'),
            'intervening text': first + self.runtime('unrelated text', 2) + last,
            'duplicate inner key': self.runtime(outer[:split] +
                '{"event":"profile_unit","sample_ns":1,"sample_ns":2}') + last,
            'nonfinite inner': self.runtime(outer[:split] +
                '{"event":"profile_unit","sample_ns":NaN}') + last,
            'overflow inner': self.runtime(outer[:split] +
                '{"event":"profile_unit","sample_ns":1e999}') + last,
            'unrelated objects': self.runtime('{"event":"unrelated","x":"' +
                '{"event":"also_unrelated"}') + self.runtime('value"}', 2),
        }
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / 'log'
            for name, raw in cases.items():
                with self.subTest(case=name):
                    path.write_text(raw)
                    baseline = profile.parse_logs([path])
                    repaired = profile.parse_logs([path], repair_interleaved=True)
                    self.assertEqual(repaired, baseline)

    def test_valid_nested_json_is_not_reinterpreted(self):
        record = {**window(), 'metadata': {'event': 'profile_unit', 'sample_ns': 3}}
        records, issues, _ = self.parse_text(self.runtime(json.dumps(record)))
        self.assertEqual(issues, [])
        self.assertEqual(len(records), 1)
        self.assertNotIn('_recovery', records[0])

    def test_crlf_provenance_preserved(self):
        outer = json.dumps(window())
        split = outer.index('"seq"') + 2
        inner = unit('U2', 'mixed_load', 1)
        raw = (self.runtime(outer[:split] + json.dumps(inner))
               + self.runtime(outer[split:], 2)).replace('\n', '\r\n')
        records, issues, _ = self.parse_text(raw)
        self.assertEqual(issues, [])
        self.assert_provenance(records, raw, [window(), inner])

    def test_recovered_fragment_restores_exact_sketch_total(self):
        first = window()
        first['parts'] = 2
        first['sketches'] = [{'name': 'stall_pc', 'total': 10, 'capacity': 2,
                             'entries': [{'key': 'a', 'weight': 6, 'error': 2}]}]
        second = {key: first[key] for key in ('event', 'run', 'stream', 'endpoint', 'window', 'seq', 'parts')}
        second.update(part=1, sketches=[{'name': 'stall_pc', 'total': 10, 'capacity': 2,
                                       'entries': [{'key': 'b', 'weight': 4, 'error': 1}]}])
        partial = profile.analyze([first])['windows'][0]
        self.assertIn('missing/duplicate/inconsistent parts', partial['rejected'])
        self.assertIn('complete SpaceSaving counters do not sum to exact total', partial['rejected'])
        text = json.dumps(second)
        split = text.index('"entries"') + 4
        raw = (self.runtime(json.dumps(first))
               + self.runtime(text[:split] + json.dumps(unit('U2', 'mixed_load', 1)), 2)
               + self.runtime(text[split:], 3))
        records, issues, _ = self.parse_text(raw)
        report = profile.analyze(records, issues)
        self.assertTrue(report['windows'][0]['accepted'])
        sketch = report['windows'][0]['sketches'][0]
        self.assertEqual(sum(entry['weight'] for entry in sketch['entries']), sketch['total'])
        self.assertEqual(sketch['total'], 10)

    def test_repair_does_not_override_semantic_rejection(self):
        invalid = {**window(), 'incomplete': True}
        text = json.dumps(invalid)
        split = text.index('"seq"') + 2
        raw = self.runtime(text[:split] + json.dumps(unit('U2', 'mixed_load', 1))) + self.runtime(text[split:], 2)
        records, issues, _ = self.parse_text(raw)
        self.assertEqual(issues, [])
        report = profile.analyze(records, issues)
        self.assertFalse(report['windows'][0]['accepted'])
        self.assertEqual(report['closure']['integrity']['status'], 'fail')

    def test_plain_interruption_has_unique_header_and_lossless_provenance(self):
        original = window()
        text = json.dumps(original)
        split = text.index('"window"') + 2
        for plain in ('guest-ready 42', 'other marker', 'é-ready\tok'):
            with self.subTest(plain=plain):
                raw = (self.runtime(text[:split] + plain).replace('\n', '\r\n')
                       + self.runtime(text[split:], 2))
                records, issues, _ = self.parse_text(raw)
                self.assertEqual(issues, [])
                self.assertEqual(len(records), 1)
                record = records[0]
                self.assertEqual({key: record[key] for key in original}, original)
                lines = raw.splitlines(keepends=True)
                provenance = record['_recovery']
                self.assertEqual(provenance['method'], 'schema-unique-plain-interleave')
                self.assertEqual(provenance['original_lines'], lines)
                preserved = provenance['plain_records'][0]
                self.assertEqual(preserved['text'], plain + '\r\n')
                reconstructed = b''.join(
                    lines[span['line'] - 1].encode('utf-8')[span['byte_start']:span['byte_end']]
                    for span in record['_source']['segments'])
                self.assertEqual(json.loads(reconstructed), original)
                span = preserved['segments'][0]
                self.assertEqual(lines[0].encode('utf-8')[span['byte_start']:span['byte_end']],
                                 (plain + '\r\n').encode('utf-8'))
                self.assertEqual(record['_source']['segments'][0]['byte_end'], span['byte_start'])
                self.assertEqual(span['byte_end'], len(lines[0].encode('utf-8')))
                report = profile.analyze(records, issues)
                self.assertTrue(report['windows'][0]['accepted'])
                self.assertEqual(report['closure']['integrity']['recoveries'], [provenance])

    def test_plain_interruption_rejects_ambiguous_string_split(self):
        text = json.dumps(window())
        split = text.index('7:8') + 1
        raw = self.runtime(text[:split] + 'guest-ready') + self.runtime(text[split:], 2)
        records, issues, _ = self.parse_text(raw)
        # The input is itself valid JSON on the first line only if the insertion
        # closes it; here every endpoint-string prefix is a possible reconstruction.
        self.assertTrue(issues)
        self.assertFalse(any('_recovery' in record for record in records))

    def test_plain_recovery_requires_every_header_field(self):
        for missing in ('endpoint', 'window', 'seq', 'part', 'parts'):
            with self.subTest(missing=missing):
                original = window()
                del original[missing]
                text = json.dumps(original)
                key = '"seq"' if missing == 'window' else '"window"'
                split = text.index(key) + 2
                raw = self.runtime(text[:split] + 'guest-ready') + self.runtime(text[split:], 2)
                records, issues, _ = self.parse_text(raw)
                self.assertTrue(issues)
                self.assertFalse(any('_recovery' in record for record in records))

    def test_plain_recovery_rejects_invalid_header_and_json_shaped_suffix(self):
        for changes in ({'part': True}, {'parts': 0}, {'part': 2, 'parts': 2},
                        {'seq': -1}, {'window': '1'}, {'endpoint': ''}):
            with self.subTest(changes=changes):
                text = json.dumps({**window(), **changes})
                split = text.index('"window"') + 2
                raw = self.runtime(text[:split] + 'guest-ready') + self.runtime(text[split:], 2)
                records, issues, _ = self.parse_text(raw)
                self.assertTrue(issues)
                self.assertFalse(any('_recovery' in record for record in records))
        text = json.dumps(window())
        split = text.index('"window"') + 2
        for suffix in ('{"event":"profile_unit"', '[1,2', '"truncated', '\\escape', '\x01'):
            with self.subTest(suffix=suffix):
                raw = self.runtime(text[:split] + suffix) + self.runtime(text[split:], 2)
                records, issues, _ = self.parse_text(raw)
                self.assertTrue(issues)
                self.assertFalse(any('_recovery' in record for record in records))

    def test_plain_recovery_never_invents_text_on_split_json(self):
        text = json.dumps(window())
        split = text.index('"window"') + 2
        raw = self.runtime(text[:split]) + self.runtime(text[split:], 2)
        records, issues, _ = self.parse_text(raw)
        self.assertTrue(issues)
        self.assertFalse(any('_recovery' in record for record in records))

    def test_plain_recovery_retains_existing_text_anchor(self):
        text = json.dumps(window())
        split = text.index('"window"') + 2
        raw = self.runtime(text[:split] + 'BUSYBOX_BOOT_PASS') + self.runtime(text[split:], 2)
        records, issues, anchors = self.parse_text(raw)
        self.assertEqual(issues, [])
        self.assertEqual(len(records), 1)
        self.assertEqual([(a['name'], a['edge'], a['timestamp_ns']) for a in anchors],
                         [('busybox', 'end', 1e6)])

    def test_cli_records_recovery_without_rewriting_log(self):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / 'log'
            output = Path(directory) / 'analysis'
            text = json.dumps(window())
            split = text.index('"seq"') + 2
            raw = self.runtime(text[:split] + json.dumps(unit('U2', 'mixed_load', 1))) + self.runtime(text[split:], 2)
            path.write_text(raw)
            self.assertEqual(profile.main([str(path), '--output', str(output), '--repair-interleaved']), 0)
            self.assertEqual(path.read_text(), raw)
            integrity = json.loads((output / 'closure.json').read_text())['integrity']
            self.assertEqual(integrity['status'], 'pass')
            self.assertEqual(integrity['recoveries'][0]['original_lines'], raw.splitlines(keepends=True))

    def test_cli_refuses_output_input_collision(self):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / 'windows.jsonl'
            raw = json.dumps(window()) + '\n'
            path.write_text(raw)
            with self.assertRaises(SystemExit):
                profile.main([str(path), '--output', directory, '--repair-interleaved'])
            self.assertEqual(path.read_text(), raw)


class BudgetTests(unittest.TestCase):
    def test_normalizations_and_unavailable_per_number_attribution(self):
        report = profile.analyze([window()])['budget']['aggregate']
        self.assertEqual(report['runnable_ns'], 10_000_000_000)
        self.assertEqual(report['ns_per_syscall']['native_guest'], 400_000_000)
        self.assertEqual(report['per_guest_second']['syscall'], .6)
        row = report['endpoints']['7:8']['by_syscall']['39']
        self.assertEqual(row['service_ns'], 6_000_000_000)
        self.assertIsNone(row['buckets_ns'])
        self.assertIsNone(row['ns_per_syscall'])

    def test_no_syscalls_does_not_divide_by_zero(self):
        record = window()
        record['syscalls'] = []
        self.assertIsNone(profile.analyze([record])['budget']['aggregate']['ns_per_syscall']['native_guest'])

    def test_storage_subtracted_once_and_blocked_excluded(self):
        record = window()
        record['phases'] = [{'event': 'SYSCALL', 'phase': 'p_lkl_syscall', 'ns': 4e9, 'storage_ns': 1e9},
                            {'event': 'SYSCALL', 'phase': 'p_linux_blocked', 'ns': 2e9}]
        result = profile.analyze([record])['budget']['aggregate']
        self.assertEqual(result['buckets_ns']['storage'], 1e9)
        self.assertEqual(result['buckets_ns']['syscall'], 3e9)
        self.assertEqual(result['buckets_ns']['linux_blocked'], 2e9)
        self.assertEqual(result['runnable_ns'], 8e9)
        self.assertEqual(sum(result['buckets_ns'].values()), 10e9)

    def test_disk_phase_is_exclusive_storage(self):
        record = window()
        record['phases'] = [{'event': 1, 'phase': 24, 'ns': 6e9}]
        self.assertEqual(profile.analyze([record])['budget']['aggregate']['buckets_ns']['storage'], 6e9)

    def test_numeric_fault_event_is_eight_not_seven(self):
        self.assertEqual(profile.phase_bucket({'event': 8, 'phase': 6}), 'projection')
        self.assertEqual(profile.phase_bucket({'event': 7, 'phase': 0}), 'unattributed')

    def test_retired_event_ids_remain_unattributed(self):
        record = window()
        record['phases'] = [{'event': 3, 'phase': 17, 'ns': 1e9},
                            {'event': 3, 'phase': 7, 'ns': 2e9},
                            {'event': 3, 'phase': 19, 'ns': 3e9}]
        result = profile.analyze([record])['budget']['aggregate']
        self.assertEqual(result['buckets_ns']['translator'], 1e9)
        self.assertEqual(result['buckets_ns']['mixed_guard'], 0)
        self.assertEqual(result['buckets_ns']['unattributed'], 5e9)
        self.assertEqual(result['guard_ns']['pin_unpin'], 0)
        self.assertEqual(result['guard_ns']['control'], 0)

    def test_unknown_qk_kept_unattributed(self):
        record = window()
        record['state_ns']['Q'] = 1e9
        record['state_ns']['R_cpu'] -= 1e9
        result = profile.analyze([record])
        self.assertEqual(result['budget']['aggregate']['buckets_ns']['unattributed'], 1e9)
        self.assertEqual(result['closure']['C2']['status'], 'unavailable')

    def test_resource_cpu_is_not_added_to_endpoint_budget(self):
        report = profile.analyze([window()])
        self.assertEqual(sum(report['budget']['aggregate']['buckets_ns'].values()), 10e9)
        resources = report['blame']['epochs'][0]['resources']
        self.assertEqual(resources[0]['kernel_ns'], 0)

    def test_all_missing_syscall_counts_remain_unavailable(self):
        record = window()
        del record['syscalls']
        result = profile.analyze([record])['budget']['aggregate']
        self.assertIsNone(result['ns_per_syscall']['native_guest'])


class SketchTests(unittest.TestCase):
    def test_replacement_bounds_not_false_exact_other(self):
        sketch = {'total': 10, 'capacity': 2,
                  'entries': [{'key': 'a', 'weight': 6, 'error': 2}, {'key': 'b', 'weight': 4, 'error': 1}]}
        result = profile.merge_sketches([sketch])
        self.assertEqual(result['status'], 'pass')
        self.assertEqual(result['other_lower'], 0)
        self.assertEqual(result['other_upper'], 3)
        self.assertEqual(result['unlisted_key_upper'], 4)

    def test_absent_key_contributes_uncertainty_on_merge(self):
        first = {'total': 10, 'capacity': 2, 'entries': [{'key': 'a', 'weight': 6, 'error': 2}, {'key': 'b', 'weight': 4, 'error': 1}]}
        second = {'total': 8, 'capacity': 2, 'entries': [{'key': 'c', 'weight': 5, 'error': 1}, {'key': 'd', 'weight': 3, 'error': 1}]}
        result = profile.merge_sketches([first, second])
        entry = next(row for row in result['entries'] if row['key'] == ['a', None])
        self.assertEqual((entry['lower'], entry['upper']), (4, 9))
        self.assertEqual(result['total'], 18)
        self.assertEqual(len(result['entries']), 4)

    def test_tag_is_part_of_key(self):
        sketch = {'total': 3, 'capacity': 3, 'entries': [{'key': 1, 'tag': 2, 'weight': 1, 'error': 0},
                                                        {'key': 1, 'tag': 3, 'weight': 2, 'error': 0}]}
        self.assertEqual(len(profile.merge_sketches([sketch])['entries']), 2)

    def test_truncated_requires_bound(self):
        sketch = {'total': 10, 'capacity': 4, 'truncated': True,
                  'entries': [{'key': 'a', 'weight': 6, 'error': 2}]}
        self.assertEqual(profile.merge_sketches([sketch])['status'], 'fail')
        sketch['omitted_bound'] = 4
        self.assertEqual(profile.merge_sketches([sketch])['status'], 'pass')

    def test_partial_full_emission_is_rejected(self):
        sketch = {'total': 10, 'capacity': 4, 'entries': [{'key': 'a', 'weight': 6, 'error': 2}]}
        self.assertEqual(profile.merge_sketches([sketch])['status'], 'fail')

    def test_fragment_totals_counted_once(self):
        record = window()
        record['sketches'] = [{'name': 'fault_page', 'total': 10, 'capacity': 2,
                               'entries': [{'key': 'a', 'weight': 6, 'error': 2}]},
                              {'name': 'fault_page', 'total': 10, 'capacity': 2,
                               'entries': [{'key': 'b', 'weight': 4, 'error': 1}]}]
        report = profile.analyze([record])
        self.assertTrue(report['windows'][0]['accepted'])
        self.assertEqual(report['sketches']['epochs'][0]['sketches']['fault_page']['total'], 10)
        self.assertEqual(set(report['sketches']['epochs'][0]['sketches']), set(profile.SKETCHES))


class ClosureAndVerdictTests(unittest.TestCase):
    def test_empty_is_unavailable_not_vacuous_pass(self):
        result = profile.analyze([])
        self.assertTrue(all(result['closure'][f'C{i}']['status'] == 'unavailable' for i in range(1, 8)))
        self.assertEqual(result['verdict']['outcome'], 'no_full_verdict')

    def test_core_sampler_running_includes_preemption(self):
        record = window()
        record['state_ns']['R_cpu'] = 3e9
        record['state_ns']['R_off'] = 1e9
        record['sampler'].pop('counts')
        record['sampler']['state'] = [4000, 0, 0, 6000, 0, 0]
        self.assertEqual(profile.analyze([record])['closure']['C5']['status'], 'pass')

    def test_all_state_phase_samples_not_used_as_busy_samples(self):
        record = window()
        record['sampler']['phase'] = record['sampler'].pop('busy_phase')
        self.assertEqual(profile.analyze([record])['closure']['C5']['status'], 'unavailable')

    def test_cumulative_cpu_snapshots_are_differenced(self):
        records = [{'event': 'profile_cpu', 'run': 'synthetic', 'timestamp_ns': 0,
                    'busy_ns': 100e9, 'idle_ns': 20e9, 'uptime_ns': 120e9, 'held_ns': 40e9,
                    'status': 0, '_ps5log_ms': 0},
                   {'event': 'profile_cpu', 'run': 'synthetic', 'timestamp_ns': 10e9,
                    'busy_ns': 106e9, 'idle_ns': 24e9, 'uptime_ns': 130e9, 'held_ns': 45e9,
                    'status': 0, '_ps5log_ms': 10000}]
        report = profile.analyze([window(), *records])
        self.assertEqual(report['closure']['C3']['status'], 'pass')
        interval = report['blame']['resource_intervals']['intervals'][0]
        self.assertEqual(interval['busy_ns'], 6e9)
        self.assertEqual(interval['held_ns'], 5e9)

    def test_global_snapshots_replace_absent_perwindow_clocks_only(self):
        snapshots = [{'event': 'profile_cpu', 'run': 'synthetic', 'timestamp_ns': 0,
                      'busy_ns': 0, 'idle_ns': 0, 'uptime_ns': 0, 'held_ns': 0,
                      'status': 0, '_ps5log_ms': 0},
                     {'event': 'profile_cpu', 'run': 'synthetic', 'timestamp_ns': 10e9,
                      'busy_ns': 6e9, 'idle_ns': 4e9, 'uptime_ns': 10e9, 'held_ns': 5e9,
                      'status': 0, '_ps5log_ms': 10000}]
        record = window()
        del record['clocks']
        result = profile.analyze([record, *snapshots])
        self.assertEqual(result['closure']['C6']['status'], 'pass')
        self.assertEqual(result['closure']['C6']['missing'], [])
        broken_window = window()
        broken_window['clocks']['uptime_end_s'] = 11
        result = profile.analyze([broken_window, *snapshots])
        self.assertEqual(result['closure']['C6']['status'], 'fail')
        self.assertEqual(result['closure']['C6']['failures'], 1)
        del snapshots[1]['_ps5log_ms']
        result = profile.analyze([record, *snapshots])
        self.assertEqual(result['closure']['C6']['status'], 'unavailable')

    def test_resource_interval_boundary_windows_remain_explicit(self):
        snapshots = [{'event': 'profile_cpu', 'run': 'synthetic', 'timestamp_ns': 1e9,
                      'busy_ns': 0, 'idle_ns': 0, 'uptime_ns': 0, 'held_ns': 0,
                      'status': 0, '_ps5log_ms': 0},
                     {'event': 'profile_cpu', 'run': 'synthetic', 'timestamp_ns': 21e9,
                      'busy_ns': 12e9, 'idle_ns': 8e9, 'uptime_ns': 20e9, 'held_ns': 10e9,
                      'status': 0, '_ps5log_ms': 20000}]
        result = profile.analyze([window(1), window(2), window(3), *snapshots])
        coverage = result['closure']['C3']['endpoint_window_coverage'][0]
        self.assertEqual(len(coverage['windows']), 1)
        self.assertEqual(len(coverage['boundary_windows']), 2)
        self.assertEqual(coverage['contained_wall_ns'], 10e9)
        self.assertEqual(coverage['left_boundary_ns'], 9e9)
        self.assertEqual(coverage['right_boundary_ns'], 1e9)

    def test_failed_cpu_snapshot_does_not_bridge_interval(self):
        records = [{'type': 'profile_cpu', 'run': 'r', 'timestamp_ns': 0, 'busy_ns': 0,
                    'idle_ns': 0, 'uptime_ns': 0, 'held_ns': 0, 'status': 0},
                   {'type': 'profile_cpu', 'run': 'r', 'timestamp_ns': 10e9, 'status': -5},
                   {'type': 'profile_cpu', 'run': 'r', 'timestamp_ns': 20e9, 'busy_ns': 10e9,
                    'idle_ns': 10e9, 'uptime_ns': 20e9, 'held_ns': 0, 'status': 0}]
        self.assertEqual(profile.resource_intervals(records)['intervals'], [])

    def test_event_arrays_supply_qk_but_not_fake_syscall_number(self):
        record = window()
        record['state_ns']['R_cpu'] -= 1e9
        record['state_ns']['Q'] = 1e9
        record['events'] = [{'event': i, 'count': 1 if i == 3 else 0,
                             'q_ns': 1e9 if i == 3 else 0, 'k_ns': 0} for i in range(10)]
        result = profile.analyze([record])
        self.assertEqual(result['budget']['aggregate']['guard_ns']['control'], 0)
        self.assertNotIn('guards', result['windows'][0]['metrics'])

    def test_sparse_complete_window_omissions_mean_zero(self):
        record = window()
        record['sparse'] = True
        del record['syscalls']
        result = profile.analyze([record])
        self.assertEqual(result['windows'][0]['syscalls'], [])
        self.assertEqual(result['budget']['aggregate']['endpoints']['7:8']['missing'], [])

    def test_tail_emission_loss_invalidates_evidence(self):
        result = profile.analyze([window(), {'event': 'profile_end', 'lost_lines': 1}])
        self.assertEqual(result['closure']['integrity']['status'], 'fail')
        self.assertFalse(result['windows'][0]['accepted'])

    def test_numeric_blame_retains_unknown_holder_caveat(self):
        record = window()
        record['cpu']['blame'] = [{'waiter': 4, 'holder': 19, 'ns': 2},
                                  {'waiter': 4, 'holder': len(profile.PHASES), 'ns': 3}]
        blame = profile.analyze([record])['blame']['epochs'][0]
        self.assertEqual({r['holder'] for r in blame['matrix']},
                         {'ctl_wait_under_lkl', 'bracket_unobserved'})
        self.assertIn('holder_at_wait_entry', blame['method'])

    def test_enabled_disabled_units_measure_overhead(self):
        records = [unit('U0', 'clock', 100, enabled=False),
                   unit('U0', 'clock', 104, enabled=True)]
        result = profile.analyze(records)
        self.assertEqual(result['verdict']['overhead']['status'], 'fail')

    def test_guest_units_inherit_command_platform(self):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / 'log'
            record = unit('U8', 'compute_loop', 100)
            del record['platform']
            path.write_text(json.dumps({'event': 'profile_command', 'platform': 'K16'}) +
                            '\n' + json.dumps(record) + '\n')
            records, issues, _ = profile.parse_logs([path])
            self.assertEqual(issues, [])
            self.assertIn('K16/U8/compute_loop/on',
                          profile.analyze(records)['units']['measurements'])

    def test_synthetic_complete_closure_population(self):
        result = profile.analyze(full_campaign())
        for check in ('C1', 'C2', 'C3', 'C4', 'C5', 'C6', 'C7', 'integrity'):
            with self.subTest(check=check):
                self.assertEqual(result['closure'][check]['status'], 'pass', result['closure'][check])
        self.assertTrue(result['verdict']['gate_passed'])

    def test_partial_c7_never_promoted(self):
        result = profile.analyze([window(), *calibration()])
        self.assertEqual(result['closure']['C7']['status'], 'unavailable')
        self.assertFalse(result['verdict']['gate_passed'])

    def test_conditional_h1_survives_unavailable_workload(self):
        result = profile.analyze([unit('U0', 'nanosleep_100us', 200000), unit('U1', 'copy8', 220000)])
        self.assertEqual(result['verdict']['hypotheses']['H1']['status'], 'supported')
        self.assertEqual(result['verdict']['outcome'], 'no_full_verdict')
        self.assertFalse(result['verdict']['gate_passed'])

    def test_negative_request_minus_sleep_not_support(self):
        result = profile.analyze([unit('U0', 'nanosleep_100us', 200000), unit('U1', 'copy8', 190000)])
        self.assertEqual(result['verdict']['hypotheses']['H1']['status'], 'not_supported')

    def test_warmup_and_error_samples_do_not_become_support(self):
        rows = [unit('U0', 'nanosleep_100us', 200000, warmup=True),
                unit('U1', 'copy8', 220000, status='error', error=22)]
        result = profile.analyze(rows)
        self.assertEqual(result['verdict']['hypotheses']['H1']['status'], 'unavailable')

    def test_host_emitter_per_operation_samples(self):
        rows = [{'event': 'profile_unit_sample', 'type': 'profile_unit', 'unit': 'U0',
                 'case': 'nanosleep_100us', 'sample': 0, 'operations': 100,
                 'elapsed_ns': 20000000, 'ns_per_operation': 200000, 'status': 'ok'}]
        result = profile.analyze(rows)['units']['measurements']['PS5/U0/nanosleep_100us/on']
        self.assertEqual(result['statistics']['p50_ns'], 200000)
        self.assertEqual(result['sample_count'], 1)

    def test_cpu_negative_kernel_residual_fails(self):
        record = window()
        record['cpu']['held_ns'] = 7e9
        self.assertEqual(profile.analyze([record])['closure']['C3']['status'], 'fail')

    def test_sampler_does_not_trust_forged_fraction(self):
        record = window()
        record['sampler']['counts']['R_cpu'] = 9000
        record['sampler']['counts']['S'] = 1000
        record['sampler']['fractions'] = {'R_cpu': .9, 'S': .1}
        self.assertEqual(profile.analyze([record])['closure']['C5']['status'], 'fail')

    def test_clocks_all_failures_are_kept(self):
        first, second = window(1), window(2)
        first['clocks']['uptime_end_s'] += 1
        second['clocks']['uptime_end_s'] += 1
        result = profile.analyze([first, second])['closure']['C6']
        self.assertEqual(result['status'], 'fail')
        self.assertEqual(result['failures'], 2)

    def test_missing_alarm_requested_90_never_passes_c7(self):
        rows = full_campaign()
        for record in rows:
            if record.get('name') == 'generator90':
                record.pop('requested_s')
        self.assertEqual(profile.analyze(rows)['closure']['C7']['status'], 'unavailable')

    def test_epoch_does_not_prorate_boundary_window(self):
        rows = [window(), {'type': 'profile_anchor', 'run': 'synthetic', 'name': 'busybox', 'edge': 'start', 'timestamp_ns': 1},
                {'type': 'profile_anchor', 'run': 'synthetic', 'name': 'busybox', 'edge': 'end', 'timestamp_ns': 10e9}]
        epoch = next(e for e in profile.analyze(rows)['budget']['epoch_coverage'] if e['name'] == 'busybox')
        self.assertEqual(epoch['windows'], [])
        self.assertEqual(len(epoch['boundary_windows']), 1)

    def test_cli_writes_exact_artifact_set(self):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / 'synthetic.jsonl'
            output = Path(directory) / 'analysis'
            path.write_text(json.dumps(window()) + '\n')
            self.assertEqual(profile.main([str(path), '--output', str(output)]), 0)
            self.assertEqual({p.name for p in output.iterdir()},
                             {'budget.json', 'closure.json', 'units.json', 'sketches.json',
                              'blame.json', 'verdict.json', 'windows.jsonl'})
            self.assertEqual(json.loads((output / 'verdict.json').read_text())['outcome'], 'no_full_verdict')


if __name__ == '__main__':
    unittest.main()
