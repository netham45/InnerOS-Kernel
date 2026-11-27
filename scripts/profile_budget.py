#!/usr/bin/env python3
"""Offline profile ledger analysis; never launches a workload.

Usage: profile_budget.py LOG [LOG ...] --output analysis/

Wire contract (all durations nanoseconds, all counters window deltas): JSON may
be bare or follow a ps5log ``[milliseconds] RUNTIME`` prefix. ``type`` selects
profile_window, profile_unit, profile_anchor or profile_overhead (``event`` is
also accepted). Window records carry run/stream, endpoint, window, seq (strictly
increasing per endpoint window, identical across zero-based part/parts).
Sparse list fields append; scalar/dict leaves must agree. Missing sequence/parts,
and malformed profile JSON are rejected, never interpolated. A new run needs a
new run ID. If omitted, each input filename is an independent run/stream.

Opt-in --repair-interleaved demultiplexes only a named JSON record interrupted
by complete named JSON records ending at physical newlines, with immediately
following same-channel RUNTIME continuations. At least one record must be a
profile record. Every payload byte must belong to exactly one complete JSON
object; duplicate keys, nonfinite values, ambiguous splits and incomplete
continuations are not repaired. Repeated interruptions are allowed only under
the same rule. A single plain-text interruption is also recoverable when exactly
one split yields a complete profile_window/profile_ledger with valid mandatory
endpoint/window/seq/part/parts fields. Plain text must be nonempty, printable
(tabs allowed), and contain no JSON brackets, braces, quotes or backslashes;
failed nested JSON cannot become plain text. The original text and newline are
retained separately, not converted into a profile record. Original logs are
never rewritten. closure.integrity.recoveries retains original physical lines
and byte-range provenance for every recovered record; window sources retain
those ranges. Unknown corruption still rejects every window in its input file
because its affected interval is unknown.

Canonical window fields: start_ns/end_ns/wall_ns; state_ns{R_cpu,R_off,Q,S,K,Z};
phases[{event,phase,ns,fetch_site?,syscall?,storage_ns?}]; event_ns{kind:{Q,S,K}};
requests[{op,count,wait_ns,poll_sleeps}]; syscalls[{nr,count,buckets_ns?}];
sketches[{name,total,capacity,entries:[{key,weight,error}]}]; cpu{wall_ns,held_ns,
busy_ns,idle_ns,blame:[{waiter,holder,ns}]}; sampler{total,counts,busy_phase}.
The emitter's sampler.state is [R_wall,unused,Q,S,K,Z], never R_cpu alone.
events[{event,count,q_ns,k_ns}] supplies exact event Q/K attribution.
clocks{ps5log_start_ms,ps5log_end_ms,uptime_start_s,uptime_end_s}; metrics{}.
An explicit empty list means measured zero; absent means unavailable unless
sparse:true declares omitted zero-count arrays in a complete multipart window.
profile_cpu cumulative timestamp/busy/idle/held/uptime_ns snapshots are differenced;
profile_global counter deltas are retained separately, not double-charged to tasks.
Phase/event names use the plan names; numeric enums use the C header order.
Syscall buckets must be measured attribution, NOT counts times global averages.
Storage is nested in phase.ns and subtracted exactly once before reassignment.
Resource CPU time is orthogonal and never added to endpoint buckets.

Unit records: platform=PS5|K4|K16|K16P, unit=U0..U11, case, enabled (bool),
samples_ns (per-operation observations), sample_ns or ns_per_operation; warmups
excluded. profile_command carries platform context for untagged guest samples.
Summary-only mean_ns/p50_ns/p99_ns/max_ns are preserved without invented samples.
Anchor records: name=busybox|generator90|generator|ubuntu_banner|ubuntu_freeze,
edge=start|end, timestamp_ns, optional endpoint, requested_s (generator90=90).
Raw BEGIN/PASS/banner/freeze and ubuntu_linux_syscall alarm(90)/exit records are
also recognized when timestamps and identity exist. Missing end anchors do not
become partial successes. profile_overhead records require measured baseline_ns
and profiled_ns for each comparable case; absent evidence blocks full verdicts.

Space-Saving weights are upper estimates. Epoch key bounds include a missing
key's possible mass in EVERY full sketch. Other mass is a bounded interval,
never total minus overestimated counters. No top-K truncation is done offline.
This module's docstring is the record/CLI reference; no results are synthesized.
"""

import argparse
from collections import defaultdict
import json
import math
from pathlib import Path
import re
import statistics

PHASES = ('p_other p_handoff p_lkl_cpu_wait p_bind p_lkl_syscall '
          'p_linux_blocked p_lkl_fault p_lkl_pin p_lkl_unpin p_lkl_fetch '
          'p_lkl_flush p_lkl_other p_vm_project p_map_census p_revoke_stop '
          'p_scratch_io p_guard_decode p_translate p_invalidate p_ctl_wait '
          'p_fork_spawn p_reimage p_log p_profile p_disk').split()
SKETCHES = ('fault_page fetch_pc native_pc stall_pc').split()
EVENTS = ('NONE SYSCALL DISCOVERY RESERVED_3 RESERVED_4 FXSTATE RESERVED_6 '
          'BAD_TARGET CPU_FAULT PAUSE').split()
STATES = ('R_cpu', 'R_off', 'Q', 'S', 'K', 'Z')
BUCKETS = ('native_guest', 'host_preemption', 'translator', 'mixed_guard',
           'projection', 'syscall', 'linux_blocked', 'logging', 'fork_exec',
           'storage', 'unattributed')
FORK_SYSCALLS = {56, 57, 58, 59, 60, 231, 322, 435}


def number(value):
    return (isinstance(value, (int, float)) and not isinstance(value, bool)
            and math.isfinite(value) and value >= 0)


def ratio(numerator, denominator):
    return numerator / denominator if denominator else None


def enum_name(value, names):
    if isinstance(value, int):
        return names[value] if 0 <= value < len(names) else 'unknown:' + str(value)
    return str(value)


def check(rows, missing=()):
    failures = [r for r in rows if not r['pass']]
    return {'status': 'fail' if failures else 'unavailable' if missing or not rows else 'pass',
            'observations': rows, 'missing': list(missing), 'failures': len(failures)}


def observation(identity, measured, expected, tolerance):
    return {'window': identity, 'measured': measured, 'expected': expected,
            'tolerance': tolerance, 'pass': abs(measured - expected) <= tolerance}


def reject_nonfinite(value):
    raise ValueError('nonfinite JSON number: ' + value)


def unique_object(pairs):
    result = {}
    for key, value in pairs:
        if key in result:
            raise ValueError('duplicate JSON key: ' + key)
        result[key] = value
    return result


def finite_json_float(text):
    value = float(text)
    if not math.isfinite(value):
        raise ValueError('nonfinite JSON number: ' + text)
    return value


def complete_named_record(text):
    """Strict recovery predicate, deliberately narrower than normal parsing."""
    try:
        record = json.loads(text, parse_constant=reject_nonfinite,
                            parse_float=finite_json_float, object_pairs_hook=unique_object)
    except (ValueError, RecursionError):
        return None
    if not isinstance(record, dict):
        return None
    name = record.get('type', record.get('event', record.get('record')))
    return record if isinstance(name, str) and name else None


RUNTIME_LINE = re.compile(
    r'^\[\s*\d+(?:\.\d+)?\s*(?:ms)?\](?P<channel>[^\r\n]*?\bRUNTIME )'
    r'(?P<payload>[^\r\n]*)\r?\n$')
NAMED_PREFIX = re.compile(r'\{\s*"(?:event|type|record)"\s*:\s*"[^"\\]+"')


def recover_interleaved(lines, start, path):
    """Return a uniquely partitioned complete group, or leave all lines alone."""
    first = RUNTIME_LINE.fullmatch(lines[start])
    if not first or not NAMED_PREFIX.match(first['payload']):
        return None
    # Never reinterpret an already decodable object (including trailing text).
    try:
        json.JSONDecoder(parse_constant=reject_nonfinite).raw_decode(first['payload'])
        return None
    except ValueError:
        pass
    outer_text, outer_spans, nested = '', [], []

    def span(index, match, begin, end):
        line = lines[index]
        offset = match.start('payload')
        return {'line': index + 1,
                'byte_start': len(line[:offset + begin].encode('utf-8')),
                'byte_end': len(line[:offset + end].encode('utf-8'))}

    for index in range(start, len(lines)):
        match = RUNTIME_LINE.fullmatch(lines[index])
        if (not match or match['channel'] != first['channel']
                or '\ufffd' in lines[index]):
            return None
        payload = match['payload']
        outer = complete_named_record(outer_text + payload) if nested else None
        candidates = []
        for marker in NAMED_PREFIX.finditer(payload):
            split = marker.start()
            if index == start and split == 0:
                continue
            record = complete_named_record(payload[split:])
            if record is not None:
                candidates.append((split, record))
        # A complete outer and a removable nested suffix are two interpretations.
        if outer is not None:
            if candidates or not any(
                    str(record.get('type', record.get('event', record.get('record')))).startswith('profile_')
                    for record in [outer, *(item[0] for item in nested)]):
                return None
            outer_spans.append(span(index, match, 0, len(payload)))
            recovered = [(outer, outer_spans), *nested]
            recovery_id = f'{path}:{start + 1}-{index + 1}'
            provenance = []
            for record, spans in recovered:
                record['_source'] = {'file': str(path), 'line': spans[0]['line'],
                                     'segments': spans, 'recovery': recovery_id}
                provenance.append({'event': record.get('event'), 'type': record.get('type'),
                                   'segments': spans})
            recovery = {'id': recovery_id, 'method': 'complete-json-interleave',
                        'file': str(path), 'line': start + 1, 'end_line': index + 1,
                        'original_lines': lines[start:index + 1], 'records': provenance,
                        'byte_ranges': 'zero-based UTF-8 offsets in each original physical line; end exclusive'}
            for record, _ in recovered:
                record['_recovery'] = recovery
            return index + 1, recovered
        if len(candidates) != 1:
            return None
        split, record = candidates[0]
        outer_text += payload[:split]
        outer_spans.append(span(index, match, 0, split))
        nested.append((record, [span(index, match, split, len(payload))]))
    return None


def window_header_valid(record):
    if (record is None or
            record.get('type', record.get('event', record.get('record'))) not in
            {'profile_window', 'profile_ledger'} or
            not isinstance(record.get('endpoint'), str) or not record['endpoint']):
        return False
    if any(not isinstance(record.get(key), int) or isinstance(record[key], bool)
           or record[key] < 0 for key in ('window', 'seq', 'part', 'parts')):
        return False
    return record['parts'] > 0 and record['part'] < record['parts']


def recover_plain_interleaved(lines, start, path):
    """Preserve one plain line only when the mandatory header proves its split."""
    if start + 1 >= len(lines):
        return None
    first = RUNTIME_LINE.fullmatch(lines[start])
    last = RUNTIME_LINE.fullmatch(lines[start + 1])
    if (not first or not last or first['channel'] != last['channel']
            or not NAMED_PREFIX.match(first['payload'])
            or any('\ufffd' in line for line in lines[start:start + 2])):
        return None
    try:
        json.JSONDecoder(parse_constant=reject_nonfinite).raw_decode(first['payload'])
        return None
    except ValueError:
        pass
    candidates = []
    # Include the no-removal split: a plain split JSON line is not an insertion.
    # Count every schema-valid split before applying the plain-text predicate.
    for split in range(1, len(first['payload']) + 1):
        record = complete_named_record(first['payload'][:split] + last['payload'])
        if window_header_valid(record):
            candidates.append((split, record))
            if len(candidates) > 1:
                return None
    if len(candidates) != 1:
        return None
    split, record = candidates[0]
    plain = first['payload'][split:]
    if (not plain.strip() or any(char in '{}[]"\\' or
            (not char.isprintable() and char != '\t') for char in plain)):
        return None

    def segment(index, begin, end):
        line = lines[index]
        return {'line': index + 1, 'byte_start': len(line[:begin].encode('utf-8')),
                'byte_end': len(line[:end].encode('utf-8'))}

    boundary = first.start('payload') + split
    spans = [segment(start, first.start('payload'), boundary),
             segment(start + 1, last.start('payload'), last.end('payload'))]
    plain_span = segment(start, boundary, len(lines[start]))
    recovery_id = f'{path}:{start + 1}-{start + 2}'
    record['_source'] = {'file': str(path), 'line': start + 1, 'segments': spans,
                         'recovery': recovery_id}
    record['_recovery'] = {
        'id': recovery_id, 'method': 'schema-unique-plain-interleave',
        'file': str(path), 'line': start + 1, 'end_line': start + 2,
        'original_lines': lines[start:start + 2],
        'records': [{'event': record.get('event'), 'type': record.get('type'),
                     'segments': spans}],
        'plain_records': [{'text': lines[start][boundary:], 'segments': [plain_span]}],
        'byte_ranges': 'zero-based UTF-8 offsets in each original physical line; end exclusive'}
    return start + 2, [(record, spans)]


def log_records(source, path, repair_interleaved):
    if not repair_interleaved:
        for line_no, line in enumerate(source, 1):
            yield line_no, line, None
        return
    lines = source.readlines()
    index = 0
    while index < len(lines):
        recovered = recover_interleaved(lines, index, path)
        if recovered is None:
            recovered = recover_plain_interleaved(lines, index, path)
        if recovered is None:
            yield index + 1, lines[index], None
            index += 1
        else:
            index, records = recovered
            for record, _ in records:
                line_no = record['_source']['line']
                yield line_no, lines[line_no - 1], record

def parse_logs(paths, repair_interleaved=False):
    records, issues, anchors = [], [], []
    stamp_re = re.compile(r'\[\s*(\d+(?:\.\d+)?)\s*(?:ms)?\]')
    for path in paths:
        platform_context = None
        with Path(path).open(encoding='utf-8', errors='replace', newline='') as source:
            for line_no, line, record in log_records(source, path, repair_interleaved):
                where = {'file': str(path), 'line': line_no}
                prefix = line.split('RUNTIME', 1)[0]
                stamp = stamp_re.search(prefix)
                ms = float(stamp.group(1)) if stamp else None
                start = line.find('{')
                recovered = record is not None
                if start >= 0 and not recovered:
                    try:
                        record, _ = json.JSONDecoder(parse_constant=reject_nonfinite).raw_decode(line[start:])
                    except (json.JSONDecodeError, ValueError) as error:
                        if 'profile_' in line:
                            issues.append({**where, 'reason': 'malformed profile JSON',
                                           'detail': str(error)})
                if isinstance(record, dict):
                    if record.get('event') == 'profile_command':
                        platform_context = record.get('platform')
                    if platform_context is not None:
                        record.setdefault('platform', platform_context)
                    if not recovered:
                        record['_source'] = where
                    record['_ps5log_ms'] = ms
                    record.setdefault('run', str(path))
                    record.setdefault('stream', record['run'])
                    records.append(record)
                # Text anchors have a real ps5log clock only; never infer a stamp.
                if ms is not None and (not recovered or
                        record['_recovery']['method'] == 'schema-unique-plain-interleave'):
                    for token, name, edge in (
                        ('BUSYBOX_BOOT_PASS', 'busybox', 'end'),
                        ('BEGIN', 'workload_begin', 'start'),
                        ('systemd ', 'ubuntu_banner', 'end'),
                        ('Freezing execution', 'ubuntu_freeze', 'end')):
                        if token in line and (token != 'BEGIN' or re.search(r'\bBEGIN\b', line)):
                            if token == 'systemd ' and not re.search(r'\bsystemd \d+.*running', line):
                                continue
                            anchors.append({'type': 'profile_anchor', 'run': str(path),
                                            'name': name, 'edge': edge,
                                            'timestamp_ns': ms * 1e6, 'clock': 'ps5log',
                                            '_source': where})
    return records, issues, anchors


def merge_part(target, source, errors, prefix=''):
    for key, value in source.items():
        if key.startswith('_') or key in {'seq', 'part', 'parts', 'type', 'record'}:
            continue
        field = prefix + key
        if key not in target:
            target[key] = value
        elif isinstance(value, list) and isinstance(target[key], list):
            target[key] = target[key] + value
        elif isinstance(value, dict) and isinstance(target[key], dict):
            merge_part(target[key], value, errors, field + '.')
        elif target[key] != value:
            errors.append('conflicting part field: ' + field)


def assemble_windows(records, parse_issues):
    groups, stream_last = {}, {}
    for record in records:
        if record.get('type', record.get('event', record.get('record'))) not in {'profile_window', 'profile_ledger'}:
            continue
        key = (str(record['run']), str(record['stream']), str(record.get('endpoint')),
               str(record.get('window')))
        group = groups.setdefault(key, {'parts': [], 'errors': [], 'sources': []})
        group['parts'].append(record)
        group['sources'].append(record.get('_source', {'file': '<injected>', 'line': 0}))
        seq = record.get('seq')
        stream = key[:3]
        previous = stream_last.get(stream)
        if not isinstance(seq, int) or isinstance(seq, bool) or seq < 0:
            group['errors'].append('missing/invalid sequence')
        elif len(group['parts']) > 1:
            if seq != group['parts'][0].get('seq'):
                group['errors'].append('inconsistent multipart sequence')
        else:
            if previous and seq != previous[0] + 1:
                reason = f'sequence discontinuity: {previous[0]} -> {seq}'
                group['errors'].append(reason)
                groups[previous[1]]['errors'].append(reason)
            stream_last[stream] = (seq, key)
        if record.get('profile_degraded'):
            group['errors'].append('profile_degraded')
        if record.get('incomplete'):
            group['errors'].append('incomplete lifetime/cross-boundary accounting')
        if record.get('endpoint') is None or record.get('window') is None:
            group['errors'].append('missing endpoint/window identity')
    windows = []
    bad_files = {issue['file'] for issue in parse_issues}
    for key, group in groups.items():
        errors = group['errors']
        parts = group['parts']
        expected = parts[0].get('parts', 1)
        indexes = [part.get('part', 0) for part in parts]
        if (not isinstance(expected, int) or isinstance(expected, bool) or expected < 1
                or any(part.get('parts', 1) != expected for part in parts)
                or not all(isinstance(index, int) for index in indexes)
                or sorted(indexes) != list(range(expected))):
            errors.append('missing/duplicate/inconsistent parts')
        merged = {}
        for part in parts:
            merge_part(merged, part, errors)
        merged['id'] = '/'.join(key)
        merged['sources'] = group['sources']
        merged['sequences'] = [part.get('seq') for part in parts]
        if any(source['file'] in bad_files for source in group['sources']):
            errors.append('malformed profile record in input; affected interval unknown')
        for field in ('wall_ns', 'start_ns', 'end_ns'):
            if field in merged and not number(merged[field]):
                errors.append('invalid ' + field)
        if not number(merged.get('wall_ns')) or merged.get('wall_ns', 0) == 0:
            errors.append('missing/nonpositive wall_ns')
        if ('start_ns' in merged and 'end_ns' in merged
                and number(merged['start_ns']) and number(merged['end_ns'])
                and merged['end_ns'] <= merged['start_ns']):
            errors.append('invalid interval')
        states = merged.get('state_ns', {})
        if not all(number(states.get(state)) for state in STATES):
            errors.append('incomplete/nonfinite/negative endpoint states')
        elif number(merged.get('wall_ns')):
            if abs(sum(states[state] for state in STATES) - merged['wall_ns']) > .005 * merged['wall_ns']:
                errors.append('C1 endpoint identity residual exceeds 0.5%')
        for field, required in (('phases', ('event', 'phase', 'ns')),
                                ('requests', ('op', 'count')),
                                ('syscalls', ('nr', 'count'))):
            rows = merged.get(field, [])
            if not isinstance(rows, list):
                errors.append('invalid sparse array: ' + field)
                continue
            for row in rows:
                if not isinstance(row, dict) or any(name not in row for name in required):
                    errors.append('incomplete sparse row: ' + field)
                    continue
                for name in ('ns', 'count', 'wait_ns', 'poll_sleeps', 'storage_ns',
                             'held_ns', 'blocked_ns', 'service_ns'):
                    if name in row and not number(row[name]):
                        errors.append('invalid ' + field + '.' + name)
                if field == 'phases' and enum_name(row.get('phase'), PHASES) not in PHASES:
                    errors.append('unknown phase')
                if field == 'phases' and enum_name(row.get('event'), EVENTS) not in EVENTS:
                    errors.append('unknown control event')
        sketch_groups = {}
        for fragment in merged.get('sketches', []):
            name = enum_name(fragment.get('name'), SKETCHES)
            target = sketch_groups.setdefault(name, {})
            merge_part(target, fragment, errors)
        merged['sketches'] = list(sketch_groups.values())
        for sketch in merged['sketches']:
            result = merge_sketches([sketch])
            errors.extend(result['errors'])
        if merged.get('sparse'):
            for field in ('phases', 'requests', 'syscalls', 'counters'):
                merged.setdefault(field, [])
        if 'events' in merged:
            event_ns = {}
            event_counts = {}
            for row in merged['events']:
                kind = enum_name(row.get('event'), EVENTS)
                if kind in event_ns or not all(number(row.get(k)) for k in ('count', 'q_ns', 'k_ns')):
                    errors.append('invalid/duplicate event aggregate')
                    continue
                event_ns[kind] = {'Q': row['q_ns'], 'K': row['k_ns']}
                event_counts[kind] = row['count']
            merged['event_ns'] = event_ns
            metrics = merged.setdefault('metrics', {})
            if set(event_counts) == set(EVENTS):
                for name, value in (('events', sum(event_counts.values())),
                                    ('faults', event_counts['CPU_FAULT'])):
                    metrics.setdefault(name, value)
        merged['rejected'] = sorted(set(errors))
        merged['accepted'] = not errors
        windows.append(merged)
    return windows


def phase_bucket(row):
    phase = enum_name(row.get('phase'), PHASES)
    event = enum_name(row.get('event', 'NONE'), EVENTS)
    if phase == 'p_linux_blocked':
        return 'linux_blocked'
    if phase == 'p_disk':
        return 'storage'
    if phase in {'p_log', 'p_profile'}:
        return 'logging'
    if phase in {'p_fork_spawn', 'p_reimage'}:
        return 'fork_exec'
    if phase in {'p_map_census', 'p_revoke_stop'}:
        return 'projection'
    if (phase in {'p_translate', 'p_invalidate'} or
            phase == 'p_lkl_fetch' and row.get('fetch_site') in {'authenticate', 'discovery', 'eager'}):
        return 'translator'
    if event == 'DISCOVERY':
        return 'translator'
    if event in {'SHARED_PRE', 'SHARED_POST', 'FXSTATE'}:
        return 'mixed_guard'
    if event in {'CPU_FAULT', 'MEMORY'} or event == 'PAUSE' and row.get('revoke_victim'):
        return 'projection'
    if event == 'SYSCALL':
        return 'fork_exec' if row.get('syscall') in FORK_SYSCALLS else 'syscall'
    return 'unattributed'


def window_budget(window):
    states = window['state_ns']
    buckets = dict.fromkeys(BUCKETS, 0)
    buckets.update(native_guest=states['R_cpu'], host_preemption=states['R_off'])
    guard = dict.fromkeys(('control', 'handling', 'pin_unpin', 'cpu_wait', 'other'), 0)
    assigned_s = 0
    issues = []
    for row in window.get('phases', []):
        ns = row.get('ns')
        if not number(ns):
            issues.append('phase missing ns')
            continue
        storage = row.get('storage_ns', 0)
        if storage > ns:
            issues.append('storage exceeds containing phase')
            continue
        assigned_s += ns
        bucket = phase_bucket(row)
        buckets[bucket] += ns - storage
        buckets['storage'] += storage
        if bucket == 'mixed_guard':
            phase = enum_name(row.get('phase'), PHASES)
            sub = ('control' if phase == 'p_ctl_wait' else
                   'pin_unpin' if phase in {'p_lkl_pin', 'p_lkl_unpin', 'p_bind'} else
                   'cpu_wait' if phase == 'p_lkl_cpu_wait' else
                   'handling' if phase in {'p_guard_decode', 'p_lkl_fetch', 'p_scratch_io',
                                          'p_vm_project', 'p_handoff', 'p_other'} else 'other')
            guard[sub] += ns - storage
    if assigned_s > states['S']:
        issues.append('exclusive phases exceed S')
    else:
        buckets['unattributed'] += states['S'] - assigned_s
    assigned_qk = 0
    for event, terms in window.get('event_ns', {}).items():
        ns = terms.get('Q', 0) + terms.get('K', 0)
        assigned_qk += ns
        bucket = phase_bucket({'event': event, 'phase': 'p_other', **terms})
        buckets[bucket] += ns
        if bucket == 'mixed_guard':
            guard['control'] += ns
    qk = states['Q'] + states['K']
    if assigned_qk > qk:
        issues.append('event Q+K exceeds endpoint Q+K')
    else:
        buckets['unattributed'] += qk - assigned_qk
    return {'buckets_ns': buckets, 'guard_ns': guard,
            'runnable_ns': window['wall_ns'] - states['Z'] - buckets['linux_blocked'],
            'issues': issues}


def summarize_budget(windows):
    endpoints = {}
    for endpoint in sorted({str(w['endpoint']) for w in windows}):
        selected = [w for w in windows if str(w['endpoint']) == endpoint]
        buckets = dict.fromkeys(BUCKETS, 0)
        guard = dict.fromkeys(('control', 'handling', 'pin_unpin', 'cpu_wait', 'other'), 0)
        runnable, calls = 0, 0
        syscall_rows = defaultdict(lambda: {'count': 0, 'buckets_ns': dict.fromkeys(BUCKETS, 0),
                                           'service_ns': None, 'held_ns': None, 'blocked_ns': None,
                                           'attribution_available': True})
        missing = []
        for window in selected:
            budget = window_budget(window)
            runnable += budget['runnable_ns']
            for key in buckets:
                buckets[key] += budget['buckets_ns'][key]
            for key in guard:
                guard[key] += budget['guard_ns'][key]
            missing.extend(budget['issues'])
            if 'syscalls' not in window:
                missing.append(window['id'] + ': syscall counts absent')
            for row in window.get('syscalls', []):
                nr = str(row['nr'])
                count = row['count']
                calls += count
                syscall_rows[nr]['count'] += count
                for field in ('service_ns', 'held_ns', 'blocked_ns'):
                    if field in row:
                        syscall_rows[nr][field] = (syscall_rows[nr][field] or 0) + row[field]
                if 'buckets_ns' not in row:
                    syscall_rows[nr]['attribution_available'] = False
                else:
                    for key, value in row['buckets_ns'].items():
                        if key in BUCKETS:
                            syscall_rows[nr]['buckets_ns'][key] += value
        for row in syscall_rows.values():
            if not row['attribution_available']:
                row['buckets_ns'] = None
                row['ns_per_syscall'] = None
            else:
                row['ns_per_syscall'] = {k: ratio(v, row['count']) for k, v in row['buckets_ns'].items()}
        endpoints[endpoint] = {'buckets_ns': buckets, 'guard_ns': guard,
                               'runnable_ns': runnable, 'syscalls': calls,
                               'ns_per_syscall': {k: ratio(v, calls) if not missing else None for k, v in buckets.items()},
                               'per_guest_second': {k: ratio(v, runnable) for k, v in buckets.items() if k != 'linux_blocked'},
                               'by_syscall': dict(syscall_rows), 'missing': missing}
    totals = {key: sum(row['buckets_ns'][key] for row in endpoints.values()) for key in BUCKETS}
    runnable = sum(row['runnable_ns'] for row in endpoints.values())
    calls = sum(row['syscalls'] for row in endpoints.values())
    return {'endpoints': endpoints, 'buckets_ns': totals, 'runnable_ns': runnable,
            'syscalls': calls,
            'ns_per_syscall': {k: ratio(v, calls) if not any(r['missing'] for r in endpoints.values()) else None for k, v in totals.items()},
            'per_guest_second': {k: ratio(v, runnable) for k, v in totals.items() if k != 'linux_blocked'},
            'guard_ns': {k: sum(row['guard_ns'][k] for row in endpoints.values()) for k in ('control', 'handling', 'pin_unpin', 'cpu_wait', 'other')}}


def merge_sketches(sketches):
    """Merge interval bounds, including uncertainty when a key is absent."""
    prepared, errors = [], []
    for sketch in sketches:
        total, capacity = sketch.get('total'), sketch.get('capacity')
        entries = sketch.get('entries', [])
        if not number(total) or not isinstance(capacity, int) or capacity < 1 or len(entries) > capacity:
            errors.append('invalid total/capacity')
            continue
        table = {}
        for entry in entries:
            key = json.dumps([entry['key'], entry.get('tag')], sort_keys=True, separators=(',', ':'))
            weight, error = entry.get('weight'), entry.get('error')
            if (key in table or not number(weight) or not number(error) or error > weight
                    or weight > total):
                errors.append('invalid/duplicate sketch counter')
                continue
            table[key] = (weight - error, weight)
        # Full SpaceSaving: an unlisted key cannot exceed the minimum counter.
        # Partial list emission must declare omitted_bound; capacity alone is not proof.
        if sketch.get('truncated'):
            absent = sketch.get('omitted_bound')
            if not number(absent):
                errors.append('truncated sketch lacks omitted_bound')
                continue
        else:
            absent = min((bound[1] for bound in table.values()), default=0) if len(table) == capacity else 0
        if not sketch.get('truncated') and sum(bound[1] for bound in table.values()) != total:
            errors.append('complete SpaceSaving counters do not sum to exact total')
        if sum(bound[0] for bound in table.values()) > total:
            errors.append('sketch lower bounds exceed total')
        prepared.append((total, table, absent))
    total = sum(row[0] for row in prepared)
    keys = set().union(*(set(row[1]) for row in prepared)) if prepared else set()
    rows = []
    for key in keys:
        lower = sum(table.get(key, (0, absent))[0] for _, table, absent in prepared)
        upper = min(total, sum(table.get(key, (0, absent))[1] for _, table, absent in prepared))
        rows.append({'key': json.loads(key), 'lower': lower, 'upper': upper, 'error_bound': upper - lower})
    rows.sort(key=lambda row: (-row['upper'], json.dumps(row['key'], sort_keys=True)))
    return {'status': 'fail' if errors else 'pass' if prepared else 'unavailable',
            'total': total, 'entries': rows, 'errors': errors,
            'unlisted_key_upper': sum(row[2] for row in prepared),
            'other_lower': max(0, total - sum(row['upper'] for row in rows)),
            'other_upper': max(0, total - sum(row['lower'] for row in rows)),
            'semantics': 'bounds, not exact residual; replacement weights overestimate'}


def summarize_units(records):
    groups = defaultdict(list)
    for record in records:
        if record.get('type', record.get('record')) not in {'profile_unit', 'perf_sample'} or record.get('warmup'):
            continue
        key = (record.get('platform', 'PS5'), record.get('unit', 'unknown'),
               record.get('case', record.get('name', 'unknown')), record.get('enabled', True))
        groups[key].append(record)
    result = {}
    for (platform, unit, case, enabled), rows in groups.items():
        samples, summaries, invalid = [], [], []
        for row in rows:
            values = row.get('samples_ns', [row['sample_ns']] if 'sample_ns' in row else
                             [row['ns_per_operation']] if 'ns_per_operation' in row else [])
            if row.get('status') in {'error', 'unavailable', 'unsupported'}:
                invalid.append('unit sample failed: ' + str(row.get('error', row.get('reason'))))
                continue
            if any(not number(value) for value in values):
                invalid.append('invalid sample')
            else:
                samples.extend(values)
            if not values:
                summaries.append({key: row[key] for key in ('mean_ns', 'p50_ns', 'p99_ns', 'max_ns', 'status', 'reason') if key in row})
        stats = None
        if samples:
            ordered = sorted(samples)
            stats = {'mean_ns': statistics.fmean(samples), 'p50_ns': statistics.median(samples),
                     'p99_ns': ordered[max(0, math.ceil(len(ordered) * .99) - 1)], 'max_ns': ordered[-1]}
        elif len(summaries) == 1 and all(number(summaries[0].get(key)) for key in ('mean_ns', 'p50_ns', 'p99_ns', 'max_ns')):
            stats = summaries[0]
        identity = '/'.join(map(str, (platform, unit, case, 'on' if enabled else 'off')))
        result[identity] = {'platform': platform, 'unit': unit, 'case': case, 'enabled': enabled,
                            'sample_count': len(samples), 'samples_ns': samples, 'statistics': stats,
                            'reported_summaries': summaries, 'errors': invalid,
                            'status': 'fail' if invalid else 'pass' if stats else 'unavailable'}
    comparisons = []
    for row in result.values():
        if row['platform'] != 'PS5' or not row['statistics']:
            continue
        for reference in ('K4', 'K16', 'K16P'):
            key = '/'.join((reference, row['unit'], row['case'], 'on' if row['enabled'] else 'off'))
            other = result.get(key)
            if other and other['statistics']:
                comparisons.append({'unit': row['unit'], 'case': row['case'], 'reference': reference,
                                    'mean_ratio': ratio(row['statistics']['mean_ns'], other['statistics']['mean_ns'])})
    return {'measurements': result, 'comparisons': comparisons,
            'histograms': [record for record in records if record.get('event') == 'profile_unit_histogram'],
            'coverage': {f'U{i}': 'available' if any(row['unit'] == f'U{i}' and row['status'] == 'pass' for row in result.values()) else 'unavailable' for i in range(12)}}


def unit_value(units, unit, case, platform='PS5', statistic='p50_ns'):
    row = units['measurements'].get('/'.join((platform, unit, case, 'on')))
    return row['statistics'].get(statistic) if row and row['status'] == 'pass' and row['statistics'] else None


def discover_anchors(records, text_anchors):
    anchors = list(text_anchors) + [r for r in records if r.get('type') == 'profile_anchor']
    for run in {a['run'] for a in anchors}:
        begins = [a for a in anchors if a['run'] == run and a['name'] == 'workload_begin']
        if not begins:
            continue
        names = {a['name'] for a in anchors if a['run'] == run}
        for name in ('busybox', 'ubuntu_banner', 'ubuntu_freeze'):
            if name in names or name.startswith('ubuntu') and 'ubuntu_banner' in names:
                anchors.append({**begins[0], 'name': name})
    for record in records:
        stamp = record.get('_ps5log_ms')
        if stamp is None:
            continue
        event = record.get('event', record.get('type'))
        base = {'type': 'profile_anchor', 'run': record['run'], 'clock': 'ps5log',
                'timestamp_ns': stamp * 1e6, 'endpoint': 'linux:' + str(record.get('pid')),
                '_source': record.get('_source')}
        if event == 'ubuntu_linux_syscall' and record.get('number') == 37 and record.get('arguments', [None])[0] == 90:
            anchors.append({**base, 'name': 'generator90', 'edge': 'start', 'requested_s': 90})
            anchors.append({**base, 'name': 'generator', 'edge': 'start'})
        elif event == 'ubuntu_linux_signal' and record.get('handler_argument') == 14:
            anchors.append({**base, 'name': 'generator90', 'edge': 'end'})
        elif event == 'linux_process_ext_user_exit':
            anchors.append({**base, 'name': 'generator', 'edge': 'end'})
    return [a for a in anchors if a['name'] != 'workload_begin']


def build_epochs(windows, anchors):
    epochs = []
    runs = sorted({w['run'] for w in windows} | {a['run'] for a in anchors})
    for run in runs:
        observed = [w for w in windows if w['run'] == run]
        epochs.append({'name': 'observed', 'run': run, 'complete': False,
                       'windows': [w['id'] for w in observed if w['accepted']],
                       'rejected_windows': [w['id'] for w in observed if not w['accepted']]})
        run_anchors = [a for a in anchors if a['run'] == run]
        for name in sorted({a['name'] for a in run_anchors}):
            for endpoint in {a.get('endpoint') for a in run_anchors if a['name'] == name}:
                selected = [a for a in run_anchors if a['name'] == name and a.get('endpoint') == endpoint]
                starts = [a for a in selected if a.get('edge') == 'start']
                ends = [a for a in selected if a.get('edge') == 'end']
                start = starts[0] if len(starts) == 1 else None
                end = ends[0] if len(ends) == 1 else None
                epoch = {'name': name, 'run': run, 'endpoint': endpoint, 'complete': bool(start and end),
                         'start': start, 'end': end, 'windows': [], 'rejected_windows': [], 'boundary_windows': [],
                         'ambiguity': len(starts) > 1 or len(ends) > 1}
                if start and end:
                    clock = start.get('clock', 'monotonic')
                    lo, hi = start['timestamp_ns'], end['timestamp_ns']
                    if end.get('clock', 'monotonic') != clock or hi <= lo:
                        epoch['complete'] = False
                    else:
                        epoch['wall_ns'] = hi - lo
                        for window in observed:
                            window_endpoint = ('linux:' + str(window.get('linux_pid'))
                                               if str(endpoint).startswith('linux:') else str(window['endpoint']))
                            if endpoint is not None and window_endpoint != str(endpoint):
                                continue
                            clocks = window.get('clocks', {})
                            left = clocks.get('ps5log_start_ms') if clock == 'ps5log' else window.get('start_ns')
                            right = clocks.get('ps5log_end_ms') if clock == 'ps5log' else window.get('end_ns')
                            if left is None or right is None:
                                continue
                            if clock == 'ps5log':
                                left, right = left * 1e6, right * 1e6
                            if left >= lo and right <= hi:
                                epoch['windows' if window['accepted'] else 'rejected_windows'].append(window['id'])
                            elif left < hi and right > lo:
                                epoch['boundary_windows'].append(window['id'])
                epochs.append(epoch)
    return epochs


def resource_intervals(records):
    """Difference cumulative CPU snapshots; never substitute zero for a failed read."""
    previous, intervals, unavailable = {}, [], []
    for record in records:
        if record.get('type') != 'profile_cpu':
            continue
        run = record['run']
        required = ('timestamp_ns', 'busy_ns', 'idle_ns', 'uptime_ns', 'held_ns')
        if record.get('status') not in (0, 'ok') or not all(number(record.get(k)) for k in required):
            unavailable.append({'run': run, 'source': record.get('_source'),
                                'reason': 'CPU snapshot failed or missing cumulative fields'})
            previous.pop(run, None)
            continue
        old = previous.get(run)
        previous[run] = record
        if old is None:
            continue
        values = {key: record[key] - old[key] for key in required}
        identity = run + '/cpu/' + str(old['timestamp_ns']) + ':' + str(record['timestamp_ns'])
        if any(value < 0 for value in values.values()) or values['timestamp_ns'] == 0:
            unavailable.append({'run': run, 'source': record.get('_source'),
                                'reason': 'CPU cumulative clock/counter reset'})
            continue
        intervals.append({'id': identity, 'run': run, 'start_ns': old['timestamp_ns'],
                          'end_ns': record['timestamp_ns'], 'wall_ns': values['timestamp_ns'],
                          'busy_ns': values['busy_ns'], 'idle_ns': values['idle_ns'],
                          'held_ns': values['held_ns'], 'uptime_ns': values['uptime_ns'],
                          'ps5log_ns': (record['_ps5log_ms'] - old['_ps5log_ms']) * 1e6
                          if number(record.get('_ps5log_ms')) and number(old.get('_ps5log_ms')) else None})
    return {'intervals': intervals, 'unavailable': unavailable,
            'snapshots_present': any(r.get('type') == 'profile_cpu' for r in records)}


def add_resource_closure(closure, resources, windows):
    if not resources['snapshots_present']:
        return
    rows, missing = [], [row['reason'] for row in resources['unavailable']]
    clock_rows, clock_missing, covered_runs, coverage = [], list(missing), set(), []
    for interval in resources['intervals']:
        identity, wall = interval['id'], interval['wall_ns']
        if wall < 10e9:
            missing.append(identity + ': less than required 10s resource interval')
        else:
            row = observation(identity, interval['busy_ns'] + interval['idle_ns'], wall, .05 * wall)
            row['held_ns'] = interval['held_ns']
            row['kernel_ns'] = interval['busy_ns'] - interval['held_ns']
            row['pass'] = row['pass'] and row['kernel_ns'] >= 0
            rows.append(row)
        complete_clocks = True
        for name in ('uptime_ns', 'ps5log_ns'):
            if number(interval[name]):
                clock_rows.append(observation(identity + '/' + name, interval[name], wall, .005 * wall))
            else:
                complete_clocks = False
                clock_missing.append(identity + ': independent ' + name + ' boundaries absent')
        if complete_clocks:
            covered_runs.add(interval['run'])
        # Whole windows only: expose excluded edges rather than prorating them.
        for endpoint in {w['endpoint'] for w in windows if w['run'] == interval['run']}:
            population = [w for w in windows if w['run'] == interval['run'] and w['endpoint'] == endpoint]
            selected = [w for w in population if w['accepted']
                        and w.get('start_ns', -1) >= interval['start_ns']
                        and w.get('end_ns', math.inf) <= interval['end_ns']]
            boundary = [w['id'] for w in population
                        if number(w.get('start_ns')) and number(w.get('end_ns'))
                        and w['start_ns'] < interval['end_ns'] and w['end_ns'] > interval['start_ns']
                        and (w['start_ns'] < interval['start_ns'] or w['end_ns'] > interval['end_ns'])]
            item = {'interval': identity, 'endpoint': endpoint, 'windows': [w['id'] for w in selected],
                    'boundary_windows': boundary, 'contained_wall_ns': sum(w['wall_ns'] for w in selected)}
            if selected:
                left = min(w['start_ns'] for w in selected)
                right = max(w['end_ns'] for w in selected)
                item.update(left_boundary_ns=left - interval['start_ns'],
                            right_boundary_ns=interval['end_ns'] - right,
                            internal_gap_ns=right - left - item['contained_wall_ns'])
                clock_rows.append(observation(identity + '/' + str(endpoint) + '/contained',
                                              item['contained_wall_ns'], right - left, .005 * (right - left)))
            else:
                item['uncovered_ns'] = wall
            coverage.append(item)
    closure['C3'] = {**check(rows, missing), 'endpoint_window_coverage': coverage}
    # Independent CPU snapshots are the real global clock boundaries. Endpoint
    # records deliberately do not read procfs every second. Replace only absent
    # per-window clock requirements for runs with a complete global clock pair;
    # never discard existing failed observations or incomplete global intervals.
    superseded = {w['id'] + ': independent ' + clock + ' boundaries absent'
                  for w in windows if w['run'] in covered_runs for clock in ('ps5log', 'uptime')}
    remaining = [reason for reason in closure['C6']['missing'] if reason not in superseded]
    closure['C6'] = {**check(closure['C6']['observations'] + clock_rows, remaining + clock_missing),
                     'clock_scope': 'global snapshot intervals plus available per-window clocks',
                     'global_clock_runs': sorted(covered_runs), 'endpoint_window_coverage': coverage}


def evaluate_closure(windows, epochs, units, issues):
    valid = [w for w in windows if w['accepted']]
    rows = {f'C{i}': [] for i in range(1, 8)}
    missing = {f'C{i}': [] for i in range(1, 8)}
    for window in windows:
        states = window.get('state_ns', {})
        wall = window.get('wall_ns')
        if number(wall) and all(number(states.get(state)) for state in STATES):
            rows['C1'].append(observation(window['id'], sum(states[state] for state in STATES), wall, wall * .005))
    for window in valid:
        identity, wall, states = window['id'], window['wall_ns'], window['state_ns']
        if window_budget(window)['buckets_ns']['unattributed']:
            missing['C2'].append(identity + ': bucket attribution incomplete')
        phases = window.get('phases')
        if phases is None:
            missing['C2'].append(identity + ': phase coverage absent')
        else:
            assigned = sum(row.get('ns', 0) for row in phases)
            other = sum(row.get('ns', 0) for row in phases if enum_name(row.get('phase'), PHASES) == 'p_other')
            other += max(0, states['S'] - assigned)
            rows['C2'].append({'window': identity, 'other_ns': other, 'S_ns': states['S'],
                               'pass': other <= .02 * states['S'] and assigned <= states['S'],
                               'budget_issues': window_budget(window)['issues']})
            if window_budget(window)['issues']:
                rows['C2'][-1]['pass'] = False
        cpu = window.get('cpu', {})
        if not all(number(cpu.get(k)) for k in ('wall_ns', 'held_ns', 'busy_ns', 'idle_ns')) or cpu.get('wall_ns', 0) < 10e9:
            missing['C3'].append(identity + ': complete >=10s CPU resource interval absent')
        else:
            cpu_wall = cpu['wall_ns']
            row = observation(identity, cpu['busy_ns'] + cpu['idle_ns'], cpu_wall, .05 * cpu_wall)
            row.update(held_ns=cpu['held_ns'], kernel_ns=cpu['busy_ns'] - cpu['held_ns'])
            row['pass'] = row['pass'] and cpu['held_ns'] <= cpu['busy_ns']
            rows['C3'].append(row)
        # Each request operation needs its own measured U1 equivalent.
        requests = window.get('requests')
        expected = 0
        if requests is None:
            missing['C4'].append(identity + ': requests absent')
        else:
            available = True
            for request in requests:
                if request['op'] == 0:
                    continue  # Poll totals, not a request operation or unit cost.
                unit = unit_value(units, 'U1', request.get('unit_case', str(request['op'])), window.get('platform', 'PS5'), 'mean_ns')
                if unit is None:
                    missing['C4'].append(identity + ': U1/' + str(request['op']) + ' absent')
                    available = False
                else:
                    expected += request['count'] * unit
            if available and phases is not None:
                actual = sum(p['ns'] for p in phases if enum_name(p['phase'], PHASES) == 'p_ctl_wait')
                rows['C4'].append(observation(identity + '/requests', actual, expected, .2 * expected))
        budget = window_budget(window)
        for count_key, unit, case, bucket in (('guard_pairs', 'U2', 'mixed_load', 'mixed_guard'),
                                              ('faults', 'U5', 'anon_first_touch', 'projection')):
            count = window.get('metrics', {}).get(count_key)
            cost = unit_value(units, unit, case, window.get('platform', 'PS5'), 'mean_ns')
            if count is None or cost is None:
                missing['C4'].append(identity + ': ' + count_key + ' or ' + unit + ' absent')
            else:
                rows['C4'].append(observation(identity + '/' + count_key, budget['buckets_ns'][bucket], count * cost, .2 * count * cost))
        sampler = window.get('sampler', {})
        n = sampler.get('total', sampler.get('count', 0))
        counts = sampler.get('counts', {})
        fractions = {state: value / wall for state, value in states.items()}
        if isinstance(sampler.get('state'), list) and len(sampler['state']) == 6:
            names = ('R_wall', 'unused', 'Q', 'S', 'K', 'Z')
            counts = dict(zip(names, sampler['state']))
            fractions = {'R_wall': (states['R_cpu'] + states['R_off']) / wall,
                         'unused': 0, **{name: states[name] / wall for name in names[2:]}}
        if not number(n) or n <= 0 or not counts or set(counts) != set(fractions):
            missing['C5'].append(identity + ': matching sampler/ledger state population absent')
        else:
            for state, count in counts.items():
                p = fractions[state]
                if not number(count) or not number(p) or p > 1:
                    rows['C5'].append({'window': identity, 'pass': False, 'reason': 'invalid sampler fraction'})
                    continue
                rows['C5'].append(observation(identity + '/' + state, count / n, p, 3 * math.sqrt(p * (1 - p) / n)))
            rows['C5'].append(observation(identity + '/population', sum(counts.values()), n, 0))
        phase_counts = sampler.get('busy_phase', sampler.get('phase') if sampler.get('phase_scope') == 'busy' else None)
        if phases is None or not isinstance(phase_counts, list) or len(phase_counts) != len(PHASES) or not number(n) or n <= 0:
            missing['C5'].append(identity + ': matching phase sample population absent')
        else:
            for index, count in enumerate(phase_counts):
                p = sum(row['ns'] for row in phases if enum_name(row['phase'], PHASES) == PHASES[index]) / wall
                if not number(count) or p > 1:
                    rows['C5'].append({'window': identity, 'pass': False, 'reason': 'invalid phase sample'})
                else:
                    rows['C5'].append(observation(identity + '/' + PHASES[index], count / n, p, 3 * math.sqrt(p * (1 - p) / n)))
        clocks = window.get('clocks', {})
        for clock, factor in (('ps5log', 1e6), ('uptime', 1e9)):
            suffix = 'ms' if clock == 'ps5log' else 's'
            lo, hi = clocks.get(clock + '_start_' + suffix), clocks.get(clock + '_end_' + suffix)
            if lo is None or hi is None:
                missing['C6'].append(identity + ': independent ' + clock + ' boundaries absent')
            else:
                rows['C6'].append(observation(identity + '/' + clock, (hi - lo) * factor, wall, .005 * wall))
    by_id = {w['id']: w for w in valid}
    required = ('busybox', 'generator90', 'ubuntu_freeze')
    for name in required:
        candidates = [e for e in epochs if e['name'] == name]
        if not candidates:
            missing['C7'].append(name + ': anchors unavailable')
        for epoch in candidates:
            if not epoch['complete'] or not epoch['windows'] or epoch['rejected_windows'] or epoch['boundary_windows']:
                missing['C7'].append(epoch['run'] + '/' + name + ': incomplete anchor/window coverage')
                continue
            # Endpoint walls overlap: compare each endpoint independently, never sum all tasks.
            sums = defaultdict(float)
            for identity in epoch['windows']:
                window = by_id[identity]
                sums[str(window['endpoint'])] += window['wall_ns']
            for endpoint, wall in sums.items():
                rows['C7'].append(observation(epoch['run'] + '/' + name + '/' + endpoint, wall, epoch['wall_ns'], 1e9))
            if name == 'generator90':
                requested = epoch['start'].get('requested_s')
                if requested != 90:
                    missing['C7'].append('generator90: measured alarm(90) arm absent')
                else:
                    rows['C7'].append(observation(epoch['run'] + '/alarm90', epoch['wall_ns'], 90e9, 1e9))
    result = {key: check(rows[key], missing[key]) for key in rows}
    rejected = [w['id'] for w in windows if not w['accepted']]
    result['integrity'] = {'status': 'fail' if rejected or issues else 'pass' if windows else 'unavailable',
                           'rejected_windows': rejected, 'parse_issues': issues}
    return result


def summarize_blame(windows):
    matrix, resources = defaultdict(int), []
    missing = []
    for window in windows:
        cpu = window.get('cpu', {})
        if 'blame' not in cpu:
            missing.append(window['id'])
        for row in cpu.get('blame', []):
            waiter = enum_name(row['waiter'], PHASES)
            holder = ('bracket_unobserved' if row['holder'] == len(PHASES) else
                      'ctl_wait_under_lkl' if row['holder'] == PHASES.index('p_ctl_wait') else
                      enum_name(row['holder'], PHASES))
            matrix[(waiter, holder)] += row['ns']
        if all(number(cpu.get(k)) for k in ('busy_ns', 'held_ns', 'idle_ns')):
            resources.append({'window': window['id'], 'held_ns': cpu['held_ns'],
                              'kernel_ns': cpu['busy_ns'] - cpu['held_ns'], 'idle_ns': cpu['idle_ns'],
                              'valid': cpu['held_ns'] <= cpu['busy_ns']})
    return {'matrix': [{'waiter': a, 'holder': b, 'ns': value} for (a, b), value in sorted(matrix.items())],
            'resources': resources, 'missing': missing, 'orthogonal_to_endpoint_budget': True,
            'method': 'holder_at_wait_entry; entire wait charged to initial observed holder',
            'caveat': 'not a changing-holder timeline; bracket_unobserved may be kernel or publication-edge uncertainty'}


def evaluate_verdict(closure, budget, units, windows, records, sketches):
    hypotheses = {f'H{i}': {'status': 'unavailable', 'reason': 'required measured evidence absent'} for i in range(14)}
    sleep = unit_value(units, 'U0', 'nanosleep_100us')
    request = unit_value(units, 'U1', 'copy8')
    if sleep is not None:
        hypotheses['H1'] = {'status': 'supported' if sleep >= 180000 else 'not_supported',
                             'scope': 'conditional U0 primitive evidence, not full campaign confirmation',
                             'sleep_p50_ns': sleep, 'threshold_ns': 180000}
    if sleep is not None and request is not None:
        delta = request - sleep
        hypotheses['H1'].update(request_p50_ns=request, request_minus_sleep_ns=delta,
                                 status='supported' if sleep >= 180000 and 0 <= delta < 30000 else 'not_supported',
                                 scope='conditional U0/U1 transport evidence; workload share and K16P replication still required')
    overhead = []
    for record in records:
        if record.get('type') == 'profile_overhead' and all(number(record.get(k)) for k in ('baseline_ns', 'profiled_ns')) and record['baseline_ns'] > 0:
            overhead.append(observation(record.get('case', 'unknown'), record['profiled_ns'], record['baseline_ns'], .03 * record['baseline_ns']))
    for key, measured in units['measurements'].items():
        if not measured['enabled'] or measured['status'] != 'pass':
            continue
        baseline = units['measurements'].get(key.rsplit('/', 1)[0] + '/off')
        if baseline and baseline['status'] == 'pass' and baseline['statistics']['mean_ns'] > 0:
            mean = baseline['statistics']['mean_ns']
            overhead.append(observation(key, measured['statistics']['mean_ns'], mean, .03 * mean))
    overhead_check = check(overhead)
    gate = all(closure[key]['status'] == 'pass' for key in closure) and overhead_check['status'] == 'pass'
    result = {'outcome': 'no_full_verdict', 'path': ['C1-C7 + integrity + overhead'],
              'gate_passed': gate, 'overhead': overhead_check, 'hypotheses': hypotheses,
              'blocked_by': [key for key, value in closure.items() if value['status'] != 'pass'] + ([] if overhead_check['status'] == 'pass' else ['overhead']),
              'modeled_fix': {'status': 'unavailable', 'reason': 'requires complete generator epoch and measured residual model terms'}}
    if not gate:
        return result
    result['path'].append('valid measured evidence')
    buckets, total = budget['buckets_ns'], budget['runnable_ns']
    guard = buckets['mixed_guard']
    phases = defaultdict(float)
    metrics = defaultdict(float)
    for window in windows:
        for row in window.get('phases', []):
            phases[enum_name(row['phase'], PHASES)] += row['ns']
        for key, value in window.get('metrics', {}).items():
            if number(value):
                metrics[key] += value
    def threshold(hypothesis, value, limit, reason):
        if value is not None:
            hypotheses[hypothesis] = {'status': 'confirmed' if value > limit else 'not_supported',
                                       'measured': value, 'threshold': limit, 'criterion': reason}
    threshold('H6', ratio(buckets['host_preemption'], buckets['native_guest'] + buckets['host_preemption']), .2, 'R_off/R_wall')
    threshold('H8', ratio(buckets['logging'], total), .01, 'logging/runnable')
    threshold('H12', ratio(buckets['storage'], total), .1, 'storage/runnable')
    waits = sum(r.get('poll_sleeps', 0) for w in windows for r in w.get('requests', []))
    requests = sum(r['count'] for w in windows for r in w.get('requests', []) if r['op'] != 0)
    guard_control = ratio(budget['guard_ns']['control'], guard)
    # The explicit ±30% replication threshold is independent of U0/U1 support.
    k16 = unit_value(units, 'U1', 'copy8', 'K16')
    k16p = unit_value(units, 'U1', 'copy8', 'K16P')
    ps_cpu = unit_value(units, 'U8', 'compute_loop')
    k_cpu = unit_value(units, 'U8', 'compute_loop', 'K16')
    if all(value is not None and value > 0 for value in (sleep, request, k16, k16p, ps_cpu, k_cpu)) and guard_control is not None and requests:
        cpu_scale = ps_cpu / k_cpu
        replication = (k16p / k16) / ((request / k16) / cpu_scale)
        confirmed = guard_control > .5 and waits / requests >= .9 and 0 <= request - sleep < 30000 and abs(replication - 1) <= .3
        hypotheses['H1'].update(status='confirmed' if confirmed else 'not_supported', scope='full criteria',
                                 guard_control_share=guard_control, polls_per_request=waits / requests,
                                 cpu_scale=cpu_scale, replication_ratio=replication)
    if metrics.get('guard_pairs') and 'modeled_publish_waits' in metrics and metrics.get('guard_request_waits'):
        per_pair = metrics.get('guard_requests', 0) / metrics['guard_pairs']
        saved = 1 - metrics['modeled_publish_waits'] / metrics['guard_request_waits']
        hypotheses['H2'] = {'status': 'confirmed' if per_pair > 4 and saved > .5 else 'not_supported',
                             'requests_per_pair': per_pair, 'modeled_wait_savings_share': saved}
    blame = summarize_blame(windows)['matrix']
    blamed = sum(row['ns'] for row in blame)
    held = sum(row['ns'] for row in blame if row['holder'] == 'ctl_wait_under_lkl')
    cpu_wait_share = ratio(phases['p_lkl_cpu_wait'], guard + buckets['syscall'])
    if blamed and cpu_wait_share is not None:
        hypotheses['H3'] = {'status': 'supported' if cpu_wait_share > .15 and held / blamed > .5 else 'not_supported',
                             'cpu_wait_share': cpu_wait_share, 'control_holder_share': held / blamed,
                             'scope': 'holder sampled at wait entry, not exact changing-holder ownership'}
    if metrics.get('guards') and 'faultable_partial_presence_guards' in metrics:
        threshold('H4', metrics['faultable_partial_presence_guards'] / metrics['guards'], .5, 'faultable partial-presence guard share')
    if metrics.get('guards') and 'guard_fetch_attempts' in metrics and 'guard_decode_fetch_ns' in metrics and guard:
        share = (metrics['guard_decode_fetch_ns'] + phases['p_guard_decode']) / guard
        attempts = metrics['guard_fetch_attempts'] / metrics['guards']
        hypotheses['H5'] = {'status': 'confirmed' if share > .2 and attempts == 3 else 'not_supported', 'share': share, 'attempts_per_guard': attempts}
    lateness = unit_value(units, 'U9', 'nanosleep_1ms_lateness', statistic='p99_ns')
    threshold('H7', lateness, 2000000, 'timer lateness p99_ns')
    if metrics.get('discoveries') and 'rediscoveries' in metrics:
        threshold('H10', metrics['rediscoveries'] / metrics['discoveries'], .1, 'rediscoveries/discoveries')
    if 'fork_refault_ns' in metrics and buckets['fork_exec']:
        threshold('H11', metrics['fork_refault_ns'] / buckets['fork_exec'], .5, 'refault/fork cost; inherent lazy installs')
    if 'dispatch_estimate_ns' in metrics and buckets['native_guest']:
        threshold('H13', metrics['dispatch_estimate_ns'] / buckets['native_guest'], .3, 'estimated dispatcher/native share')
    livelocks = []
    for window in windows:
        m = window.get('metrics', {})
        stall = next((s for s in window.get('sketches', []) if enum_name(s['name'], SKETCHES) == 'stall_pc'), None)
        if window['wall_ns'] >= 30e9 and m.get('events', 0) > 1000 and m.get('new_syscalls') == 0 and m.get('unchanged_generation_retry') is True and stall:
            merged = merge_sketches([stall])
            if merged['status'] == 'pass' and merged['total'] and any(e['lower'] / merged['total'] > .8 for e in merged['entries']):
                livelocks.append(window['id'])
    if livelocks:
        hypotheses['H9'] = {'status': 'confirmed', 'windows': livelocks, 'criterion': '>=30s, >1000 events, no syscalls, top1 lower bound >80%, unchanged generation retry'}
        result['path'].append('livelock')
    else:
        result['path'].append('largest bucket: ' + max(buckets, key=buckets.get))
    result['outcome'] = 'measured_hypotheses_only'
    return result


def guard_model(epoch, windows, references, units, hypotheses):
    """Plan §6.2 arithmetic, only with measured source terms and a complete epoch."""
    missing = []
    if epoch['name'] not in {'generator', 'generator90'} or not epoch['complete']:
        return {'status': 'unavailable', 'reason': 'complete generator epoch required'}
    pairs = sum(w.get('metrics', {}).get('guard_pairs', 0) for w in windows)
    if not pairs:
        missing.append('completed guard pair count')
    ps_cpu = unit_value(units, 'U8', 'compute_loop')
    k_cpu = unit_value(units, 'U8', 'compute_loop', 'K16')
    transport = unit_value(units, 'U1', 'copy8', 'K16')
    if not all(number(value) and value > 0 for value in (ps_cpu, k_cpu, transport)):
        missing.append('U8 PS5/K16 compute scale and K16 U1 copy8')
    reference = [w for w in references if w.get('platform') == 'K16'
                 and w.get('unit') == 'U2' and w.get('case') == 'mixed_load']
    reference_pairs = sum(w.get('metrics', {}).get('guard_pairs', 0) for w in reference)
    if not reference_pairs or any('event_ns' not in w for w in reference):
        missing.append('K16 U2-tagged guard Q/K ledger and pair count')
    if any('guard_requests' not in w.get('metrics', {}) for w in windows):
        missing.append('guard-specific request counts')
    if hypotheses['H5']['status'] != 'confirmed' and any('guard_decode_fetch_ns' not in w.get('metrics', {}) for w in windows):
        missing.append('guard-specific decode fetch duration')
    if hypotheses['H4']['status'] == 'confirmed' and any('direct_after_pairs' not in w.get('metrics', {}) for w in windows):
        missing.append('measured H4 pairs becoming DIRECT')
    if missing:
        return {'status': 'unavailable', 'missing': missing}
    scale = ps_cpu / k_cpu
    phase_totals = defaultdict(float)
    for window in windows:
        for row in window.get('phases', []):
            if enum_name(row['event'], EVENTS) in {'SHARED_PRE', 'SHARED_POST', 'FXSTATE'}:
                phase_totals[enum_name(row['phase'], PHASES)] += row['ns']
    request_count = sum(w['metrics']['guard_requests'] for w in windows)
    after_pairs = pairs
    if hypotheses['H4']['status'] == 'confirmed':
        after_pairs -= sum(w['metrics']['direct_after_pairs'] for w in windows)
    if after_pairs < 0:
        return {'status': 'fail', 'reason': 'DIRECT pair reduction exceeds measured pairs'}
    terms = {'N_pairs': after_pairs,
             'n_req_after': 2 if hypotheses['H2']['status'] == 'confirmed' else request_count / pairs,
             'U1_after_ns': transport * scale,
             'pin_ns': phase_totals['p_lkl_pin'] / pairs,
             'unpin_ns': phase_totals['p_lkl_unpin'] / pairs,
             'scratch_io_ns': phase_totals['p_scratch_io'] / pairs,
             'decode_after_ns': 0 if hypotheses['H5']['status'] == 'confirmed' else
             (phase_totals['p_guard_decode'] + sum(w['metrics']['guard_decode_fetch_ns'] for w in windows)) / pairs}
    for term in ('Q', 'K'):
        total = sum(terms.get(term, 0) for w in reference for event, terms in w['event_ns'].items()
                    if event in {'SHARED_PRE', 'SHARED_POST', 'FXSTATE'})
        terms[term + '_after_ns'] = total / reference_pairs * scale
    projected = terms['N_pairs'] * (terms['n_req_after'] * terms['U1_after_ns'] +
                sum(terms[name] for name in ('pin_ns', 'unpin_ns', 'scratch_io_ns', 'decode_after_ns', 'Q_after_ns', 'K_after_ns')))
    return {'status': 'modeled_not_measured', 'terms': terms, 'projected_guard_ns': projected,
            'within_generator_alarm': projected <= 90e9,
            'sources': {'endpoint_windows': [w['id'] for w in windows],
                        'reference_windows': [w['id'] for w in reference],
                        'units': ['PS5/U8/compute_loop/on', 'K16/U8/compute_loop/on', 'K16/U1/copy8/on'],
                        'n_req_after': 'two publishes per pair only when H2 confirmed'},
            'unresolved_defects': [key for key, value in hypotheses.items()
                                   if key not in {'H0', 'H13'} and value['status'] in {'unavailable', 'supported'}],
            'interpretation': 'counterfactual model; not proof that unmeasured defects are absent'}


def analyze(records, issues=(), anchors=()):
    records = [{**record, 'run': record.get('run', '<injected>'),
                'stream': record.get('stream', record.get('run', '<injected>')),
                'type': record.get('type', record.get('event', record.get('record')))}
               for record in records]
    issues = list(issues)
    for record in records:
        if (record.get('type') == 'profile_end' and
                (record.get('lost_lines', 0) or record.get('lost_allocations', 0))):
            issues.append({**record.get('_source', {'file': '<injected>', 'line': 0}),
                           'reason': 'emitter lost lines or endpoint allocations',
                           'lost_lines': record.get('lost_lines'), 'lost_allocations': record.get('lost_allocations')})
    windows = assemble_windows(records, issues)
    anchors = discover_anchors(records, anchors)
    epochs = build_epochs(windows, anchors)
    units = summarize_units(records)
    valid = [w for w in windows if w['accepted']]
    budgets, sketch_epochs, blame_epochs = [], [], []
    by_id = {w['id']: w for w in valid}
    for epoch in epochs:
        selected = [by_id[identity] for identity in epoch['windows']]
        identity = {key: epoch.get(key) for key in ('run', 'name', 'endpoint', 'complete')}
        budgets.append({**identity, **summarize_budget(selected)})
        sketch_epochs.append({**identity, 'sketches': {name: merge_sketches([s for w in selected for s in w.get('sketches', []) if enum_name(s['name'], SKETCHES) == name]) for name in SKETCHES}})
        blame_epochs.append({**identity, **summarize_blame(selected)})
    closure = evaluate_closure(windows, epochs, units, issues)
    closure['integrity']['recoveries'] = list({
        record['_recovery']['id']: record['_recovery']
        for record in records if '_recovery' in record}.values())
    resources = resource_intervals(records)
    add_resource_closure(closure, resources, windows)
    budget = summarize_budget(valid)
    ps5_windows = [w for w in valid if w.get('platform', 'PS5') == 'PS5']
    verdict = evaluate_verdict(closure, summarize_budget(ps5_windows), units, ps5_windows, records, sketch_epochs)
    verdict['epochs'] = []
    for epoch in epochs:
        selected = [by_id[identity] for identity in epoch['windows']]
        if not selected or any(w.get('platform', 'PS5') != 'PS5' for w in selected):
            continue
        coverage = epoch['complete'] and not epoch['rejected_windows'] and not epoch.get('boundary_windows')
        epoch_closure = {**closure, 'epoch_coverage': {'status': 'pass' if coverage else 'unavailable'}}
        item = evaluate_verdict(epoch_closure, summarize_budget(selected), units, selected, records, [])
        if item['gate_passed']:
            item['modeled_fix'] = guard_model(epoch, selected, valid, units, item['hypotheses'])
            model = item['modeled_fix']
            if model['status'] == 'modeled_not_measured' and not model['unresolved_defects']:
                item['hypotheses']['H0'] = {'status': 'supported' if not model['within_generator_alarm'] else 'not_supported',
                                           'scope': 'explicit counterfactual model, not an executed fix',
                                           'projected_guard_ns': model['projected_guard_ns']}
                item['outcome'] = 'inherent_mixed_model' if not model['within_generator_alarm'] else 'defect_dominated_model'
        verdict['epochs'].append({'run': epoch['run'], 'name': epoch['name'], 'endpoint': epoch.get('endpoint'), **item})
    return {'windows': windows, 'budget': {'epochs': budgets, 'aggregate': budget, 'epoch_coverage': epochs,
                                          'mapping': 'PROFILING_PLAN.md section 1.5; explicit unattributed remainder; resource ledger separate'},
            'closure': closure, 'units': units, 'sketches': {'epochs': sketch_epochs},
            'blame': {'epochs': blame_epochs, 'resource_intervals': resources,
                      'global_counters': [r for r in records if r.get('type') == 'profile_global']},
            'verdict': verdict}


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('logs', nargs='+', type=Path)
    parser.add_argument('--output', '--output-dir', required=True, type=Path)
    parser.add_argument('--repair-interleaved', action='store_true',
                        help='losslessly demultiplex uniquely recoverable RUNTIME JSON; retain raw provenance')
    args = parser.parse_args(argv)
    inputs = {path.resolve() for path in args.logs}
    outputs = [args.output / (name + '.json') for name in
               ('budget', 'closure', 'units', 'sketches', 'blame', 'verdict')]
    outputs.append(args.output / 'windows.jsonl')
    if any(path.resolve() in inputs for path in outputs):
        parser.error('analysis output would overwrite an input log')
    records, issues, anchors = parse_logs(args.logs, repair_interleaved=args.repair_interleaved)
    report = analyze(records, issues, anchors)
    args.output.mkdir(parents=True, exist_ok=True)
    for name in ('budget', 'closure', 'units', 'sketches', 'blame', 'verdict'):
        (args.output / (name + '.json')).write_text(json.dumps(report[name], indent=2, sort_keys=True, allow_nan=False) + '\n')
    with (args.output / 'windows.jsonl').open('w') as output:
        for window in report['windows']:
            output.write(json.dumps(window, sort_keys=True, allow_nan=False) + '\n')
    # Unavailable closure is a useful analysis result, not a successful campaign.
    print(json.dumps({'output': str(args.output), 'windows': len(report['windows']),
                      'rejected': sum(not w['accepted'] for w in report['windows']),
                      'outcome': report['verdict']['outcome']}))
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
