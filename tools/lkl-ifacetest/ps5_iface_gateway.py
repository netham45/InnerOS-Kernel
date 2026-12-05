#!/usr/bin/env python3
# Resume and skip policy: iface_ledger.py (ps5/iface/results-ledger.json).
"""Connect to a user-authorized Phase 3 runtime and durably collect per-ID records.

Do not connect to a console without the Main operator's explicit approval.
"""
import hashlib
import argparse
from collections import deque
import json
import os
from pathlib import Path
import socket
import signal
import sys
import re
import time

from iface_collector import accept as _collector_accept, durable_new
from iface_callplan import PlanIndex
from iface_ledger import Ledger


def receive_line(stream):
    line = stream.readline(1024)
    if not line or not line.endswith(b'\n'):
        raise ConnectionError('runtime closed connection or sent truncated message')
    return line.decode('ascii').rstrip('\n')


def e27_signals_qualify(observations):
    expected = (signal.SIGILL, signal.SIGTRAP, signal.SIGFPE)
    return len(observations) == 4 and all(
        item['signal'] and (i >= 3 or item['signal'] == expected[i])
        for i, item in enumerate(observations))


CALLBACK_TIMEOUT_STAGES = {1: 'firing', 2: 'draining',
                           3: 'worker retirement', 4: 'registration'}

STEP_STAGES = frozenset((
    'entry-before-catalog-ready', 'catalog-ready-send',
    'catalog-count-received', 'catalog-allocate', 'catalog-allocated',
    'case-ready-send', 'case-selected', 'begin-send',
    'begin-acknowledged', 'case-setup', 'dispatch-setup',
    'syscall504-bases', 'syscall504-args', 'module-state-copyout',
    'e27-vector', 'clone-allocate', 'park-signals',
    'fault-worker-allocate', 'fault-worker-create', 'callback-stage',
))


def case_order(cases):
    """Keep native IDs stable while executing callback experiments last."""
    return sorted(range(len(cases)), key=lambda index: (
        1, cases[index]['binding']['callback_rank'], index)
        if cases[index]['binding'] and
        cases[index]['binding'].get('phase') == 'callback'
        else (0, index, index))


def shared_crash_cases(cases, ledger, plans, force):
    """Never invoke another case's identical module fixture after a recorded crash.

    A skipped sibling is NOT_RUN, not a fabricated crash/pass. The original
    case-specific crash remains in the ledger until the fixture is repaired.
    """
    if ledger is None or plans is None:
        return {}
    crashed = set()
    for case in cases:
        entry = ledger.valid_entry(case)
        if entry and entry['status'] == 'crash':
            crashed.update(call['callee'] for call in
                           plans.get(case['inventory_id'], {}).get('arm_calls', ())
                           if call.get('defined_in_families'))
    return {
        index: call['callee']
        for index, case in enumerate(cases)
        if case['inventory_id'] not in force
        for call in plans.get(case['inventory_id'], {}).get('arm_calls', ())
        if call.get('defined_in_families') and call['callee'] in crashed
    }

def _compiled_fw_table_contract():
    root = Path(__file__).resolve().parents[2]
    ids = (root / 'core/target/ps5/ps5_fw_ids.h').read_text()
    wire = (root / 'ps5/fw/table/ps5_fw_table.h').read_text()
    digest = re.search(r'^#define PS5_FW_ID_SET_SHA256 "([0-9a-f]{64})"$',
                       ids, re.MULTILINE)
    schema = re.search(r'^#define PS5_FW_TABLE_VERSION (\d+)u$',
                       wire, re.MULTILINE)
    if digest is None or schema is None:
        raise ValueError('generated firmware table contract unavailable')
    return digest.group(1), int(schema.group(1))


def run(stream, root, run_id, catalog, module_build=None, ledger=None, force=(), case_delay=0.0, plans=None):
    cases = catalog['cases']
    if (catalog['target'] != 'ps5' or catalog['firmware'] != '10.60' or
            not cases or cases[-1]['inventory_id'] != 'ps5.user_exception_delivery.e27' or
            any(case['index'] != index for index, case in enumerate(cases))):
        raise ValueError('PS5 10.60 catalog needs ordered native IDs followed by E27')
    e27_index = len(cases) - 1
    host_only = {i: case['binding']['kind'] for i, case in enumerate(cases)
                 if case['binding'] and case['binding']['kind'] in
                 ('family_static', 'family_forbidden')}
    static_count = sum(kind == 'family_static' for kind in host_only.values())
    if static_count:
        id_set_sha256, table_schema = _compiled_fw_table_contract()
        if (module_build is None or module_build.get('target') != 'ps5' or
                module_build.get('firmware') != 'runtime-table' or
                module_build.get('fw_id_set_sha256') != id_set_sha256 or
                module_build.get('fw_table_schema') != table_schema or
                module_build.get('static_case_count') != static_count or
                module_build.get('catalog_sha256') != hashlib.sha256(
                    json.dumps(catalog, sort_keys=True, separators=(',', ':')).encode()).hexdigest() or
                not module_build.get('sha256')):
            raise ValueError('static-only results require matching compiled module and catalog receipts')
    carried, carried_indexes = [], set()
    if ledger is not None:
        ledger.recover_in_flight(run_id)
        for index, case in enumerate(cases):
            if index in host_only or case['inventory_id'] in force:
                continue
            entry = ledger.valid_entry(case)
            if entry and entry['status'] in ('good', 'fail', 'crash'):
                carried_indexes.add(index)
                carried.append(dict(inventory_id=case['inventory_id'], status=entry['status'],
                                    run_id=entry['run_id'], analysis=entry.get('analysis')))
    shared_crashes = shared_crash_cases(cases, ledger, plans, force)
    shared_crashes = {index: name for index, name in shared_crashes.items()
                      if index not in carried_indexes and index not in host_only}
    host_only.update({index: 'shared_crash' for index in shared_crashes})
    root.mkdir(mode=0o700, parents=True, exist_ok=False)
    sequences = {}
    order = [index for index in case_order(cases) if index not in carried_indexes]
    position = 0
    timeout_case = None
    failures = 0
    begun = False
    catalog_announced = False
    host_counts = {'STATIC_ONLY': 0, 'FORBIDDEN': 0, 'NOT_RUN': 0}
    observations = []
    while True:
        line = receive_line(stream)
        if line.startswith(('PHASE3_ACK ', 'PHASE2_ACK ')):
            # fsync the first file and its directory before ACKing its name.
            path = root / 'phase3-markers.log'
            record = f'{time.time():.3f} {line}\n'.encode()
            if not path.exists():
                durable_new(path, record)
            else:
                with path.open('ab') as markers:
                    markers.write(record)
                    markers.flush()
                    os.fsync(markers.fileno())
            stream.write(b'K')
            stream.flush()
            continue
        if line.startswith('IFACE_STEP '):
            match = re.fullmatch(
                r'IFACE_STEP (\d+) ([a-z][a-z0-9-]*) a=([0-9a-f]{16}) b=([0-9a-f]{16})',
                line)
            if not match or match[2] not in STEP_STAGES:
                raise ValueError(f'invalid runtime step: {line!r}')
            index = int(match[1])
            startup = match[2].startswith(('entry-', 'catalog-'))
            if (startup and index != 0xffffffff or
                    not startup and (index >= len(cases) or
                                     (begun and index != order[position]))):
                raise ValueError(f'runtime step index mismatch: {line!r}')
            path = root / 'phase3-steps.log'
            record = f'{time.time():.3f} {line}\n'.encode()
            if not path.exists():
                durable_new(path, record)  # fsync file and directory before the first ACK
            else:
                with path.open('ab') as steps:
                    steps.write(record)
                    steps.flush()
                    os.fsync(steps.fileno())
            stream.write(b'K')
            stream.flush()
            continue
        if line.startswith('PHASE3_RESULT '):
            durable_new(root / 'terminal.txt', (line + '\n').encode())
            expected_status = '46 ' if timeout_case else '0 '
            if (position != len(order) or begun or
                    f'status={expected_status}' not in line or
                    (timeout_case and 'quarantined=1 ' not in line)):
                raise RuntimeError('runtime terminated before all cases completed or failed to pin callback state')
            durable_new(root / 'summary.json', (json.dumps(dict(
                run_id=run_id, target='ps5', firmware='10.60', **PROVENANCE,
                selected=position, failures=failures, host_only=host_counts,
                callback_timeout=timeout_case, carried=carried,
                exit_status=int(bool(failures)))) + '\n').encode())
            return position, failures
        parts = line.split()
        if line == 'IFACE_READY':
            if not catalog_announced:
                stream.write(f'IFACE_COUNT {len(cases)}\n'.encode())
                stream.flush()
                catalog_announced = True
                continue
            while position < len(order) and order[position] in host_only:
                index = order[position]
                case = cases[index]
                status = ('STATIC_ONLY' if host_only[index] == 'family_static'
                          else 'NOT_RUN' if host_only[index] == 'shared_crash'
                          else 'FORBIDDEN')
                record = dict(run_id=run_id, seq=position * 2, kind='BEGIN',
                              catalog_index=index, inventory_id=case['inventory_id'], target='ps5',
                              firmware='10.60', build_target='ps5',
                              origin='host_ledger' if status == 'NOT_RUN' else 'host_build',
                              observed_on_console=False, binding=case['binding'])
                accept(root, record, sequences)
                result = dict(record, seq=position * 2 + 1, kind='RESULT',
                              status=status, checks=0, failed_checks=0,
                              qualified=False, exit_status=1 if status == 'NOT_RUN' else 0,
                              elapsed_ns=0)
                if status == 'STATIC_ONLY':
                    result['proof_sha256'] = module_build['sha256']
                if status == 'NOT_RUN':
                    result['reason'] = ('shares crashed module fixture ' +
                                        shared_crashes[index])
                    failures += 1
                accept(root, result, sequences)
                host_counts[status] += 1
                position += 1
            if position < len(order):
                index = order[position]
                binding = cases[index]['binding'] or {}
                owner = binding.get('runtime_owner', 'SELF')
                if owner not in ('SELF', 'THREAD'):
                    raise ValueError('unqualified user runtime owner')
                witnesses = binding.get('witnesses', [])
                if any(w not in ('register_callee_saved', 'sigprocmask_set_query_restore',
                                 'thr_self_tid', 'clone_private_vector',
                                 'fault_sibling', 'callback_reentry',
                                 'user_segment_selectors', 'private_vector_identity',
                                 'user_fsbase_get', 'user_gsbase_get') for w in witnesses):
                    raise ValueError('unqualified user runtime witness')
                mode = owner
                for witness, suffix in (
                    ('sigprocmask_set_query_restore', '+SIGMASK'),
                    ('thr_self_tid', '+TID'),
                    ('clone_private_vector', '+CLONE'),
                    ('fault_sibling', '+FAULT'),
                    ('callback_reentry', '+REENTER'),
                    ('user_segment_selectors', '+SELECTORS'),
                    ('private_vector_identity', '+VECTOR'),
                    ('user_fsbase_get', '+FSBASE'),
                    ('user_gsbase_get', '+GSBASE'),
                ):
                    if witness in witnesses:
                        mode += suffix
                if case_delay:
                    time.sleep(case_delay)  # lets the previous RESULT/log data drain before the next BEGIN
                stream.write(f'IFACE_CASE {index} {mode}\n'.encode())
            else:
                stream.write(b'IFACE_END\n')
            stream.flush()
            continue
        if not parts:
            raise ValueError('empty runtime frame')
        if parts[0] == 'IFACE_BEGIN' and len(parts) == 2:
            if begun or position == len(order) or int(parts[1]) != order[position]:
                raise ValueError('BEGIN index mismatch or repeated')
            index = order[position]
            record = dict(run_id=run_id, seq=position * 2, kind='BEGIN',
                          catalog_index=index, inventory_id=cases[index]['inventory_id'],
                          target='ps5', firmware='10.60', build_target='ps5',
                          binding=cases[index]['binding'])
            if plans is not None:
                # Write-ahead option A: the static call plan is durable before the case may run.
                ident = cases[index]['inventory_id']
                record['call_plan'] = plans.get(ident, dict(inventory_id=ident,
                                                           note='no family fixture: original explicit binding or NI'))
            accept(root, record, sequences)  # file + directory fsync before ACK
            if ledger is not None:
                ledger.begin(cases[index], run_id)  # in-flight marker is durable before the ACK
            begun = True
            stream.write(b'K')
            stream.flush()
            continue
        if parts[0] == 'IFACE_E27' and len(parts) == 7:
            if not begun or position == len(order) or order[position] != e27_index or int(parts[1]) != len(observations):
                raise ValueError('unexpected E27 exception record')
            observations.append(dict(vector=['ud2', 'int3', 'divide_zero', 'int_0x80'][len(observations)],
                                     signal=int(parts[2]), si_code=int(parts[3]),
                                     si_addr='0x' + parts[4], mc_trapno=int(parts[5]),
                                     mc_err=int(parts[6])))
            stream.write(b'K')
            stream.flush()
            continue
        if parts[0] == 'IFACE_RESULT' and len(parts) in (7, 8):
            if not begun or position == len(order) or int(parts[1]) != order[position]:
                raise ValueError('RESULT before matching BEGIN')
            index, status_code, checks, failed, elapsed, word = (
                int(parts[1]), int(parts[2]), int(parts[3]), int(parts[4]),
                int(parts[5]), int(parts[6], 16))
            detail = int(parts[7], 16) if len(parts) == 8 else DETAIL_NONE
            if status_code not in (1, 2, 3, 4) or checks > 65535 or failed > checks + 1 or elapsed < 0 or (
                    word != (0x4946410000000000 | status_code << 32 | checks << 16 | failed)):
                raise ValueError('malformed result word')
            binding = cases[index]['binding'] or {}
            timed_out = status_code == 4
            if timed_out and (binding.get('phase') != 'callback' or
                              checks not in CALLBACK_TIMEOUT_STAGES or failed != 1):
                raise ValueError('callback timeout without an executing final-phase fixture')
            if index == e27_index and status_code == 1 and not e27_signals_qualify(observations):
                raise ValueError('passing E27 must include delivered expected signals')
            status = {1: 'pass', 2: 'fail', 3: 'NOT_IMPLEMENTED', 4: 'fail'}[status_code]
            qualified = status == 'pass' and checks > 0 and failed == 0
            record = dict(run_id=run_id, seq=2 * position + 1, kind='RESULT',
                          catalog_index=index, inventory_id=cases[index]['inventory_id'],
                          target='ps5', firmware='10.60', build_target='ps5',
                          status=status, checks=checks, failed_checks=failed,
                          qualified=qualified, exit_status=0 if qualified else 1,
                          elapsed_ns=elapsed, binding=binding)
            if detail != DETAIL_NONE and detail >> 48 == 0x0b5e:
                value = detail & 0xffffffffffff          # a failed fixture's observed value (low 48 bits)
                record['observed'] = {'hex': f'0x{value:x}', 'decimal': value, 'signed32': None, 'bits': 48}
            elif detail != DETAIL_NONE and detail >> 48 == 0x5fa1:
                record['first_failed_check'] = detail & 0xffff   # 1-based ordinal inside the fixture
            elif detail != DETAIL_NONE:
                # td_retval[1]: the value the fixture actually read (unsigned 64-bit; the module's own check decides pass/fail)
                record['observed'] = {'hex': f'0x{detail:x}', 'decimal': detail,
                                      'signed32': detail - (1 << 32) if detail & 0x80000000 and detail < (1 << 32) else None}
            if index == e27_index:
                record['observations'] = observations
            if timed_out:
                record['reason'] = ('callback timeout: ' +
                                    CALLBACK_TIMEOUT_STAGES[checks] + ', state pinned')
                record['module_pinned'] = True
                timeout_case = cases[index]['inventory_id']
            accept(root, record, sequences)
            if ledger is not None:
                if status == 'NOT_IMPLEMENTED':
                    ledger.forget(cases[index], run_id)
                else:
                    ledger.finish(cases[index], run_id, qualified, checks, failed,
                                  reason=record.get('reason'))
            failures += not qualified
            stream.write(b'K')
            stream.flush()
            begun = False
            observations = []
            position += 1
            if timed_out:
                for remaining in order[position:]:
                    skipped = cases[remaining]
                    if (skipped['binding'] or {}).get('phase') != 'callback':
                        raise ValueError('callback phase includes an unpinned standard case')
                    begin = dict(run_id=run_id, seq=position * 2, kind='BEGIN',
                                 catalog_index=remaining, inventory_id=skipped['inventory_id'],
                                 target='ps5', firmware='10.60', build_target='ps5',
                                 origin='host_ledger', observed_on_console=False,
                                 binding=skipped['binding'])
                    accept(root, begin, sequences)
                    accept(root, dict(begin, seq=position * 2 + 1, kind='RESULT',
                                      status='NOT_RUN', checks=0, failed_checks=0,
                                      qualified=False, exit_status=1, elapsed_ns=0,
                                      reason='suite stopped after callback timeout in ' +
                                      timeout_case), sequences)
                    failures += 1
                    position += 1
            continue
        raise ValueError(f'unknown runtime message: {line!r}')


def abnormal_end_report(directory, error, ledger=None, cases=None, run_id=None):
    """Write-ahead evidence names the culprit: the last BEGIN without a RESULT.

    Every BEGIN is fsynced and ACKed before the runtime executes the case, so
    after a console freeze the first unmatched BEGIN is the case that was
    executing. This only reads what the collector already made durable.
    """
    try:
        records = sorted(directory.glob('??????-*.json'))
        loaded = [json.loads(path.read_text()) for path in records]
        done = {r['catalog_index'] for r in loaded if r['kind'] == 'RESULT'}
        unmatched = [r for r in loaded if r['kind'] == 'BEGIN' and
                     r['catalog_index'] not in done]
        steps_path = directory.parent / 'phase3-steps.log'
        if steps_path.exists():
            with steps_path.open() as steps:
                last_steps = [line.rstrip('\n') for line in deque(steps, maxlen=3)]
        else:
            last_steps = []
        report = {
            'error': f'{type(error).__name__}: {error}',
            'records_durable': len(loaded),
            'last_records': loaded[-3:],
            'last_runtime_steps': last_steps,
            'executing_case_when_runtime_ended': unmatched[-1] if unmatched else None,
        }
        path = directory / 'abnormal-end.json'
        durable_new(path, (json.dumps(report, sort_keys=True, indent=1) + '\n').encode())
        if ledger is not None and unmatched:
            case = cases[unmatched[-1]['catalog_index']]
            if isinstance(error, (OSError, ConnectionError)):
                # A lost console connection after a durable BEGIN: record the culprit.
                ledger.crashed(case, run_id, reason=report['error'])
            else:
                ledger.forget(case, run_id)  # host/protocol error: nothing was proven either way
        return str(path)
    except Exception:
        return None


# Provenance stamped on EVERY BEGIN/RESULT record (S1: results record target, firmware, commit and blob sha).
PROVENANCE = {}
DETAIL_NONE = 0xdead0de7a110dead   # module sentinel: the case reports no observed value
HARNESS_PATHS = ('ps5', 'tools/lkl-ifacetest', 'core/target/ps5')


def accept(root, record, sequences):
    return _collector_accept(root, dict(record, **PROVENANCE), sequences)


def git_provenance(repo):
    """{'harness_commit': HEAD sha, 'harness_dirty': bool (tracked/untracked changes under the harness paths)}.
    Refuses (ValueError) outside a git work tree: a result without a commit would not be reproducible."""
    import subprocess
    def git(*args):
        done = subprocess.run(['git', '-C', str(repo), *args], capture_output=True, text=True, timeout=60)
        if done.returncode:
            raise ValueError(f'git {" ".join(args)} failed: {done.stderr.strip()}')
        return done.stdout
    commit = git('rev-parse', 'HEAD').strip()
    if not re.fullmatch(r'[0-9a-f]{40}', commit):
        raise ValueError(f'unexpected git HEAD {commit!r}')
    dirty = bool(git('status', '--porcelain', '--untracked-files=normal', '--', *HARNESS_PATHS).strip())
    return {'harness_commit': commit, 'harness_dirty': dirty}


def connect_with_retry(host, port, interval, window):
    """Attach as soon as the runtime listens; the gateway is the ONLY thing that may connect to 9634."""
    deadline = time.monotonic() + window
    while True:
        try:
            return socket.create_connection((host, port), timeout=15)
        except OSError:
            if time.monotonic() + interval > deadline:
                raise
            time.sleep(interval)

def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--host', required=True)
    parser.add_argument('--port', type=int, required=True)
    parser.add_argument('--module-build', type=Path,
                        help='compiled module build.json required for static-only cases')
    parser.add_argument('--output', required=True, type=Path)
    parser.add_argument('--run-id', required=True)
    parser.add_argument('--catalog', required=True, type=Path,
                        help='the exact catalog JSON the module was built from (ps5_catalog.py output)')
    parser.add_argument('--ledger', type=Path, default=Path(__file__).resolve().parents[2] / 'ps5/iface/results-ledger.json',
                        help='persistent results ledger (default ps5/iface/results-ledger.json)')
    parser.add_argument('--loader-sha256', required=True,
                        help='SHA-256 of the user runtime ELF that loads the module (recorded per result)')
    parser.add_argument('--force', action='append', default=[], metavar='INVENTORY_ID',
                        help='re-run this case even if the ledger holds a valid entry (repeatable)')
    parser.add_argument('--case-delay', type=float, default=0.25,
                        help='seconds to wait before releasing each case so logs drain (default 0.25)')
    parser.add_argument('--connect-interval', type=float, default=2.0,
                        help='seconds between connection attempts to the runtime (default 2)')
    parser.add_argument('--connect-window', type=float, default=120.0,
                        help='give up connecting after this many seconds (default 120)')
    args = parser.parse_args()
    # Everything that can fail offline is checked before the console connection.
    try:
        catalog = json.loads(args.catalog.read_text())
        receipt = json.loads(args.module_build.read_text()) if args.module_build else None
        if receipt:
            blob = args.module_build.parent / 'iface-module.blob'
            if hashlib.sha256(blob.read_bytes()).hexdigest() != receipt['sha256']:
                raise ValueError('static proof build blob checksum mismatch')
        if not re.fullmatch(r'[0-9a-f]{64}', args.loader_sha256):
            raise ValueError('--loader-sha256 must be 64 lowercase hex digits')
        known = {case['inventory_id'] for case in catalog['cases']}
        unknown = [i for i in args.force if i not in known]
        if unknown or not 0 <= args.case_delay <= 10:
            raise ValueError(f'unknown --force IDs {unknown} or --case-delay outside 0..10')
        index = PlanIndex(Path(__file__).resolve().parents[2])
        plans = {case['inventory_id']: index.plan(case) for case in catalog['cases']
                 if (case.get('binding') or {}).get('kind') == 'family'}
        PROVENANCE.clear()
        PROVENANCE.update(git_provenance(Path(__file__).resolve().parents[2]))
        PROVENANCE['blob_sha256'] = receipt.get('sha256') if receipt else None
        ledger = Ledger(args.ledger, Path(__file__).resolve().parents[2], catalog['firmware'],
                        args.loader_sha256, receipt.get('sha256') if receipt else None,
                        provenance={k: v for k, v in PROVENANCE.items() if k.startswith('harness_')})
    except Exception as exc:
        print(f'PS5 interface run not started: {exc}', file=sys.stderr)
        return 1
    try:
        conn = connect_with_retry(args.host, args.port, args.connect_interval, args.connect_window)
    except OSError as exc:
        print(f'PS5 interface run not started: runtime never listened on {args.host}:{args.port}: {exc}',
              file=sys.stderr)
        return 1
    with conn:
        conn.settimeout(30)  # longest callback stage is 12 s; silence beyond this is an abnormal end
        with conn.makefile('rwb', buffering=0) as stream:
            try:
                count, failures = run(stream, args.output, args.run_id, catalog, receipt,
                                      ledger, frozenset(args.force), args.case_delay, plans)
            except Exception as exc:
                print(f'PS5 interface run stopped: {exc}', file=sys.stderr)
                report = abnormal_end_report(args.output / args.run_id, exc, ledger,
                                             catalog['cases'], args.run_id)
                if report:
                    print(f'abnormal end recorded: {report}', file=sys.stderr)
                return 1
    print(f'processed {count} cases, failures {failures}, evidence {args.output}')
    return int(bool(failures))


if __name__ == '__main__':
    raise SystemExit(main())
