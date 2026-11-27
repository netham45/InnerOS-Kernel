#!/usr/bin/env python3
"""Exercise K7 orchestration with explicitly simulated component/guest records.

Frozen source is fetched from the real repository commit with git show.
No VM, SSH, actual driver, or Linux PID 1 is executed by this regression.
"""

import argparse
from contextlib import redirect_stdout
import hashlib
import io
import json
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import threading
import time
from types import SimpleNamespace

import core_matrix as matrix

ROOT = Path(__file__).resolve().parents[2]


# What the simulated controller actually needs from a source tree: the drivers, harness and wrappers (scripts/*.py, scripts/kvm-kmod/*.py) and the K6 reference's loader + controller sources
# (core_matrix.REFERENCE_SOURCE_PATHS) - a few hundred small files.  Freezing the WHOLE work tree (17669 tracked files, 2.8 GB incl. artifacts/) once per matrix and
# hard-linking it once per component row (up to 123 rows x ~17.7k links per case) made this test take ~250 s at ~1.9 cores while exercising nothing the whole tree adds.
SIMULATED_SOURCE = ('scripts/*.py', 'scripts/kvm-kmod/*.py', 'scripts/matrix-ops/**/*', *(path + '/**/*' for path in matrix.REFERENCE_SOURCE_PATHS))
SIMULATED_SKIP_DIRS = {'__pycache__', 'build', '.git'}
SIMULATED_SKIP_SUFFIXES = {'.o', '.ko', '.d', '.pyc', '.a', '.so'}


def simulated_source_files():
    """Repo-relative files of SIMULATED_SOURCE, enumerated from the file system (so it works in a git work tree AND in a frozen export that has no .git): build output
    directories, objects and caches are skipped, and a built binary named like its source directory (tools/lklctl/lklctl) is not a source."""
    found = set()
    for pattern in SIMULATED_SOURCE:
        for path in ROOT.glob(pattern):
            relative = path.relative_to(ROOT)
            if not path.is_file() and not path.is_symlink():
                continue
            if SIMULATED_SKIP_DIRS & set(relative.parts) or path.suffix in SIMULATED_SKIP_SUFFIXES or (path.parent.name == path.name and not path.suffix):
                continue
            found.add(relative)
    return sorted(found)


def source_repository(parent):
    """The git repository the simulated matrix freezes its source from: a throw-away repository committing the CURRENT contents of SIMULATED_SOURCE (so the test exercises the
    working-tree drivers/harness, committed or not), through the same freeze_source / git archive / git show code path as a real run."""
    repository = Path(parent) / 'simulated-source-repository'
    repository.mkdir(parents=True)
    names = simulated_source_files()
    assert any(name.as_posix() == 'scripts/core-k0.py' for name in names) and any(name.parts[:2] == ('kmod', 'lkl_loader') for name in names), 'simulated source enumeration is empty'
    for name in names:
        (repository / name).parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(ROOT / name, repository / name, follow_symlinks=False)
    identity = ['-c', 'user.name=matrix-simulation', '-c', 'user.email=matrix-simulation@localhost', '-c', 'commit.gpgsign=false']
    for arguments in (['init', '-q'], ['add', '-A'], [*identity, 'commit', '-q', '--no-verify', '-m', 'simulated source']):
        subprocess.run(['git', *arguments], cwd=repository, check=True, capture_output=True)
    return repository


class SimulatedGuest:
    simulation = True

    def __init__(self, driver_bytes, failures=None, wakelat=None, rendezvous=False):
        self.driver_bytes = driver_bytes
        self.failures = failures or {}
        self.wakelat = wakelat or {}                 # row id -> simulated wakelat_prof (p50 us, waker gaps); None = the row's summary has no wakelat measurement
        self.lock = threading.Lock()
        self.owners = {}
        self.max_concurrency = 0
        # rendezvous: the first slot owner to start waits (bounded) until a second slot is held too, so that 'two slots overlapped' is a property of the controller's
        # scheduling (it must start rows on different slots concurrently), not of how the OS happens to interleave the worker threads.
        self.rendezvous = rendezvous
        self.overlap = threading.Event()
        self.calls = []
        self.roots = set()
        self.source_inode = None

    def recovery_budget(self, source):
        # This is a simulated controller, not a fallback for an old harness.
        # Real execution always uses NativeBackend's immutable capability gate.
        for filename, expected in self.driver_bytes.items():
            assert (source / filename).read_bytes() == expected
            assert (source / filename).stat().st_mode & 0o222 == 0
        shared = next((source.parent.parent / 'source-cache').iterdir())
        visible = source / 'scripts/core-k0.py'
        cached = shared / 'scripts/core-k0.py'
        assert visible.stat().st_ino == cached.stat().st_ino
        with self.lock:
            if self.source_inode is None:
                self.source_inode = visible.stat().st_ino
            assert self.source_inode == visible.stat().st_ino
        return 0

    def control(self, source, row, action, extra, directory, budget, *, deadline=None):
        acquired = False
        with self.lock:
            slot = row['slot']
            if action == 'reset':
                if slot in self.owners:
                    assert self.owners.pop(slot) == row['id'], 'two components overlapped in one slot'
                else:
                    self.owners[slot] = row['id']
                    acquired = True
                    self.max_concurrency = max(self.max_concurrency, len(self.owners))
                    if len(self.owners) >= 2:
                        self.overlap.set()
            else:
                assert self.owners[slot] == row['id']
            self.calls.append({'component': row['id'], 'slot': slot, 'action': action, 'extra': extra})
        if acquired and self.rendezvous and not self.overlap.is_set():
            assert self.overlap.wait(10), 'the controller never held a second slot while this one was held'
        if action == 'up':
            assert extra[extra.index('--tier') + 1] == row['tier']
            assert not row['component'].startswith('k5-'), 'K5 must own its forwarding/up configuration'
            assert row['component'] != 'smoke', 'the smoke owns its up (ssh forward) and staging'
        assert not (row['component'] == 'smoke' and action in ('up', 'run', 'stage-inputs')), 'the smoke owns its VM: the controller only resets the slot around it'
        if action == 'run':
            assert ('DIAG_CAPTURE' in extra[-1] or
                    (row['tier'] == '14m' and 'KLKLMEMGUARD' in extra[-1] and 'vm.memguard.desc' in extra[-1]))
        return {'action': action, 'exit_status': 0, 'timed_out': False, 'ok': True,
                'simulation': True, 'records': [{'exit_status': 0, 'timed_out': False, 'panic_detected': False}]}

    def driver(self, command, source, directory, budget, *, timeout=None):
        with self.lock:
            assert source not in self.roots, 'components shared a fixture ROOT'
            self.roots.add(source)
        row_id = directory.name
        ledger = Path(command[command.index('--output') + 1])
        script = Path(command[1])
        assert script.is_relative_to(source)
        assert script.read_bytes() == self.driver_bytes[str(script.relative_to(source))]
        blob = Path(command[command.index('--blob') + 1])
        assert blob.is_relative_to(source) and blob.is_file()
        if row_id.startswith('k0-pagecache-'):
            assert script.relative_to(source) == Path(matrix.PAGECACHE_DRIVER) and '--blob-kind' not in command
            assert blob.parent.name == 'core' and (blob.parent / 'bundle/manifest.json').is_file()       # production blob + its bundle
        elif row_id.startswith('smoke-'):
            assert script.relative_to(source) == Path(matrix.SMOKE_DRIVER) and '--blob-kind' not in command and blob.parent.name == 'core'      # production blob only
            assert ('--profile' in command) == (row_id == 'smoke-14m') and (row_id != 'smoke-14m' or command[command.index('--profile') + 1] == 'memguard')
        elif row_id.startswith('k0-'):
            assert command[command.index('--blob-kind') + 1] == 'core'
            assert Path(command[command.index('--abi-headers') + 1]).is_dir()
        if command[command.index('--tier') + 1] == '14m' and script.name == 'core-k1.py':
            assert '--memguard' in command
        if row_id.startswith('k1-production-'):
            assert '--production' in command and blob.parent.name == 'core'
        if row_id.startswith('k6-'):
            assert '--allow-pid1' in command and command[command.index('--runs') + 1] == '1'
            assert command[command.index('--run-budget') + 1] == '900'
            assert command[command.index('--stall-timeout') + 1] == '120'
            assert command[command.index('--init-timeout') + 1] == '300'
        failure = self.failures.get(row_id)
        status = 7 if failure == 'exit' else -9 if failure == 'timeout' else 0
        timed_out = failure == 'timeout'
        guest = {'kind': 'command', 'simulation': True,
                 'guest': {'panic_detected': failure == 'panic', 'timed_out': timed_out,
                           'boottime_before': 'simulated-boot-1',
                           'boottime_after': 'simulated-boot-2' if failure == 'panic' else 'simulated-boot-1',
                           'qmp_reset_events': [{'event': 'RESET'}] if failure == 'panic' else [],
                           'new_vmcores': [{'path': '/var/crash/vmcore.0.gz'}] if failure == 'panic' else []}}
        with ledger.open('a') as output:
            output.write(json.dumps(guest) + '\n')
            # A lying exit-0 summary must not hide a nested panic.
            summary = {'kind': 'summary', 'qualified': status == 0, 'simulation': True, 'exit_status': status, 'timed_out': timed_out}
            if row_id.startswith('k6-'):
                summary['probes'] = simulated_k6_probes(row_id, simulated_wakelat(row_id, self.wakelat))
            output.write(json.dumps(summary) + '\n')
        scratch = source / 'build/private-fixtures/fixtures.ext4'
        scratch.parent.mkdir()
        with scratch.open('wb') as output:
            output.truncate(64 * 1024 * 1024)
        time.sleep(0.02)
        return {'exit_status': status, 'timed_out': timed_out, 'simulation': True, 'elapsed_seconds': 0.02}


def simulated_wakelat(row_id, overrides=None):
    """A realistic per-row wakelat_prof (p50 us, waker gaps), or None for a row whose summary lacks the measurement.  Matrix #3 measured p50 13-21 us and 35-280 gaps per row, with the
    odd 25 us row and one 987-gap row (k6-11.0-r20, p50 13: where the scheduler put the two threads) on a shared host; none of them may fail a group."""
    if overrides and row_id in overrides:
        return overrides[row_id]
    h = int(hashlib.sha256(row_id.encode()).hexdigest()[:8], 16)
    if row_id in ('k6-11-r3', 'k6-11.0-r7', 'k6-14-r2'):
        return 25, 60 + h % 100
    if row_id == 'k6-11.0-r20':
        return 13, 987
    return 15 + h % 6, 35 + (h >> 8) % 120


def simulated_wakelat_p50(row_id, overrides=None):
    found = simulated_wakelat(row_id, overrides)
    return None if found is None else found[0]


def simulated_k6_probes(row_id, wakelat):
    records = [dict(source='fixtures/getppid.c', measurement=dict(probe='getppid'))]
    if wakelat is not None:
        p50, gaps = wakelat
        records.append(dict(source='fixtures/wakelat_prof.c', passed=True,
                            measurement=dict(probe='wakelat_prof', n=1490, spin_us=300, settle_us=200, p50_us=p50, p90_us=p50 + 7, p99_us=p50 + 18,
                                             max_us=300, ran_inside=1490, waker_gaps=gaps, limit_p50_us=40, limit_gaps=1400)))
    return dict(passed=True, records=records)


def make_simulated_pair(path):
    for variant in ('core', 'core-test'):
        directory = path if variant == 'core' else path.with_name(path.name + '-test')
        bundle = directory / 'bundle'
        include = bundle / 'core/include'
        include.mkdir(parents=True)
        header = include / 'simulated.h'
        header.write_text('/* simulated matrix input, never a runnable blob */\n')
        blob = (0x0045524F434C4B4C).to_bytes(8, 'little') + bytes(8)
        blob += int(variant == 'core-test').to_bytes(4, 'little') + bytes(4)
        (directory / 'lkl-core.bin').write_bytes(blob)
        manifest = {'blob_sha256': hashlib.sha256(blob).hexdigest(),
                    'files': {'core/include/simulated.h': matrix.digest(header)},
                    'source': {'snapshot_sha256': 'a' * 64}, 'simulation': True}
        (bundle / 'manifest.json').write_text(json.dumps(manifest))


def test_pair_provenance():
    cases = (
        ('legacy-match', False, False, False, False, False, True),
        ('legacy-mismatch', True, False, False, False, False, False),
        ('scoped-match', True, True, False, False, False, True),
        ('scoped-mismatch', True, True, True, False, False, False),
        ('scoped-wrong-blob', True, True, False, True, False, False),
        ('scoped-missing-test', True, True, False, False, True, False),
        ('flat-match', True, True, False, False, False, True),
        ('flat-mismatch', True, True, True, False, False, False),
        ('flat-wrong-blob', True, True, False, True, False, False),
        ('flat-missing-test', True, True, False, False, True, False),
    )
    results = []
    with tempfile.TemporaryDirectory(prefix='core-pair-provenance-') as temporary:
        for name, dirty_differs, detached, scoped_differs, wrong_blob, missing_test, accepted in cases:
            root = Path(temporary) / name
            pair = root / 'pair'
            make_simulated_pair(pair)
            for index, origin in enumerate((pair, pair.with_name(pair.name + '-test'))):
                manifest_path = origin / 'bundle/manifest.json'
                manifest = json.loads(manifest_path.read_text())
                manifest['source']['snapshot_sha256'] = ('b' if dirty_differs and index else 'a') * 64
                manifest_path.write_text(json.dumps(manifest))
                if detached and not (missing_test and index):
                    proof = {
                        'artifact': {
                            'blob_sha256': '0' * 64 if wrong_blob and index else matrix.digest(origin / 'lkl-core.bin'),
                            'bundle_manifest_sha256': matrix.digest(manifest_path),
                        },
                        'build_inputs_sha256': ('d' if scoped_differs and index else 'c') * 64,
                        'digest_format': 'sha256-canonical-path-kind-executable-content-v1',
                        'attestation': 'SIMULATED unit-test inputs, never real compiled artifacts',
                    }
                    if name.startswith('flat-'):
                        proof.update(proof.pop('artifact'))
                        proof.pop('digest_format')
                        proof['format'] = 'core-published-build-inputs-v1'
                        proof['build_inputs_format'] = 'source-scopes-content-v1'
                    origin.with_name(origin.name + '.build-inputs.json').write_text(json.dumps(proof))
            try:
                record = matrix.freeze_pair(pair, root / 'bank', name)
            except ValueError:
                assert not accepted, name + ': valid pair rejected'
                results.append({'case': name, 'accepted': False})
            else:
                assert accepted, name + ': invalid pair accepted'
                expected_kind = 'scoped_build_inputs' if detached else 'whole_tree_source'
                assert record['source_identity']['kind'] == expected_kind
                if detached:
                    for variant in record['variants'].values():
                        proof_path = Path(variant['build_inputs_proof']['path'])
                        assert proof_path.exists() and proof_path.stat().st_mode & 0o222 == 0
                        assert matrix.digest(proof_path) == variant['build_inputs_proof']['sha256']
                results.append({'case': name, 'accepted': True})
    return results


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', type=Path, default=ROOT / 'artifacts/kvm-core-matrix-simulation.json')
    parser.add_argument('--provenance-only', action='store_true', help='run only small host pair-identity regressions')
    args = parser.parse_args()
    provenance_cases = test_pair_provenance()
    if args.provenance_only:
        print(json.dumps({'passed': True, 'real_guest_executed': False, 'cases': provenance_cases}))
        return 0
    output_dir = args.output.resolve().parent / args.output.stem
    output_dir.mkdir(parents=True, exist_ok=True)
    outcomes = []
    with tempfile.TemporaryDirectory(prefix='core-matrix-simulated-inputs-') as temporary:
        repository = source_repository(temporary)
        commit = matrix.resolve_commit(repository, 'HEAD')
        drivers = {name: matrix.git(repository, 'show', commit + ':' + name) for name in matrix.DRIVERS}
        pair = Path(temporary) / 'simulated-pair'
        make_simulated_pair(pair)
        reference = Path(temporary) / 'simulated-reference'
        make_simulated_pair(reference)
        paired_same = {f'k6-{tier}-c{i}': simulated_wakelat(f'k6-{tier}-r{i}') for tier in ('11', '14') for i in range(1, 4)}        # each control measures what its candidate row measured: the same host load, the same blob behaviour
        wakelat_cases = {'k6-paired': paired_same,
                         'k6-paired-regression': dict(paired_same, **{f'k6-11-r{i}': (31, 400) for i in range(1, 4)}),     # candidate rows 1.7x p50 / 4x gaps of the reference rows (p50 15-20, gaps 35-155)
                         'k6-wakelat-missing': {'k6-11-r2': None},                                   # a qualified real row without its wakelat measurement
                         'k6-wakelat-slow': {f'k6-11-r{i}': (26, 900) for i in range(1, 6)},         # the pre-fix wake path (p50 25-30 us, 700+ gaps) on every row of a tier
                         'k6-wakelat-gaps': {f'k6-11-r{i}': (16, 800) for i in range(1, 6)}}        # p50 fine but the waker is preempted at 800 of 1500 wakes in every row
        for name, components, include_k6, failures in (
            ('full', list(matrix.BASE_COMPONENTS), True, {}),
            ('full-production', list(matrix.BASE_COMPONENTS), True, {}),
            ('full-production-110', list(matrix.BASE_COMPONENTS), True, {}),
            ('failed-production-gate', list(matrix.BASE_COMPONENTS), True, {'k3-production-14': 'exit'}),
            ('failed-gate', ['k2', 'k3', 'k4', 'k5-socket', 'k5-network-package'], True, {'k3-14': 'exit'}),
            ('panic-and-timeout', ['k0'], False, {'k0-14': 'panic', 'k0-11': 'timeout'}),
            ('k6-wakelat-missing', list(matrix.BASE_COMPONENTS), True, {}),
            ('k6-wakelat-slow', list(matrix.BASE_COMPONENTS), True, {}),
            ('k6-wakelat-gaps', list(matrix.BASE_COMPONENTS), True, {}),
            ('k6-paired', ['k2', 'k3', 'k4'], True, {}),
            ('k6-paired-regression', ['k2', 'k3', 'k4'], True, {}),
        ):
            backend = SimulatedGuest(drivers, failures, wakelat_cases.get(name), rendezvous=True)          # six slots: at least two must be held at once
            options = SimpleNamespace(driver_sha=commit, blob_pair=pair, pair_name='simulated-pair',
                                      slots=['1', '2', '3', '4', '5', '6'], components=components,
                                      include_k6=include_k6, component_timeout=30, execute=True,
                                      dry_run=False, output=output_dir / (name + '.json'), host='kvmhost')
            options.include_production = name in ('full-production', 'full-production-110', 'failed-production-gate')
            options.k6_runs_11 = 30 if options.include_production else 5
            if name.startswith('k6-paired'):
                options.k6_runs_11, options.k6_reference_pair, options.k6_reference_name = 3, reference, 'simulated-reference'
                options.k6_reference_source = commit if name == 'k6-paired' else None
            if name == 'full-production-110':
                options.tiers, options.k6_runs_110 = list(matrix.ALL_TIERS), 30
            with redirect_stdout(io.StringIO()):
                status = matrix.run(options, repository, backend=backend)
            record = json.loads(options.output.read_text())
            assert record['simulation'] and not record['qualified']
            assert record['driver_commit'] == commit
            assert record['source_extractions'] == 1 and record['source_cache_removed']
            assert not Path(record['shared_source_cache']).parent.exists()
            assert not backend.owners, backend.owners
            assert backend.max_concurrency >= 2
            assert record['drivers'] == {filename: hashlib.sha256(data).hexdigest() for filename, data in drivers.items()}
            rows = {row['id']: row for row in record['components']}
            if name == 'full-production-110':
                assert status == 0 and record['selected_passed'] and len(rows) == 72 + 18 + 30 + 3
                assert record['tiers'] == list(matrix.ALL_TIERS) and record['k7_complete_scope']
                found = [simulated_wakelat(f'k6-11.0-r{i}') for i in range(1, 31)]
                expected_p50, expected_gaps = sorted(f[0] for f in found), sorted(f[1] for f in found)
                assert record['k6_groups']['11.0'] == dict(required_runs=30, rows=[f'k6-11.0-r{i}' for i in range(1, 31)], qualified=True,
                                                          wakelat_p50_median_us=(expected_p50[14] + expected_p50[15]) / 2, wakelat_p50_group_limit_us=22,
                                                          wakelat_p50_samples=expected_p50, wakelat_gaps_median=(expected_gaps[14] + expected_gaps[15]) / 2,
                                                          wakelat_gaps_group_limit=300, wakelat_gaps_samples=expected_gaps, wakelat_group_ok=True,
                                                          wakelat_n_median=1490, wakelat_n_group_min=1000, wakelat_n_samples=[1490] * 30, wakelat_n_ok=True,
                                                          control_rows=[], control_failures=[], control_off_window=[], control_slow_valid=[], uncontrolled_rows=[], wakelat_evidence_rows=None, wakelat_absolute_ok=True, wakelat_absolute_applies=True, wakelat_measurable_rows=30, wakelat_unmeasurable=False,
                                                          host_load_median=None, host_load_max=None, wakelat_pair_ok=None, wakelat_pair=None)
                assert 25 in expected_p50 and max(expected_p50[:-1]) <= 20 and 987 in expected_gaps      # a 25 us outlier row and a 987-gap row (k6-11.0-r20), the group still qualifies
                assert all(group['qualified'] and group['wakelat_group_ok'] for group in record['k6_groups'].values())
                assert all(rows[f'{name}-11.0']['tier'] == '11.0' for name in ('k0', 'k1', 'k1-production', 'k2', 'k3', 'k4'))
                assert rows['k5-network-package-production-11.0']['variant'] == 'core'      # ONE pair for every tier
                assert 'k0-11.0' in rows and 'k0-14m' in rows and 'k1-14m' in rows
            elif name in ('full', 'full-production'):
                assert status == 0 and record['selected_passed'] and len(rows) == (74 if options.include_production else 32)
                assert all(row['exit_status'] == 0 and row['qualified'] for row in rows.values())
                assert all(name in rows for name in ('k0-14m', 'k1-14m', 'k1-production-14m'))
                assert record['k7_complete_scope'] == options.include_production
                assert record['k6_driver_flags'] == list(matrix.K6_DRIVER_FLAGS)
                assert set(record['results_by_blob_sha256']) == {row['blob_sha256'] for row in rows.values()}
                assert all(group['qualified'] for group in record['results_by_blob_sha256'].values())
            elif name == 'k6-wakelat-missing':
                assert status == 1 and not record['selected_passed']
                assert all(rows[f'k6-11-r{i}']['qualified'] for i in range(1, 6))             # the rows themselves are fine ...
                group = record['k6_groups']['11']
                assert not group['wakelat_group_ok'] and not group['qualified'] and len(group['wakelat_p50_samples']) == 4      # ... the group cannot judge a missing measurement
                assert record['k6_groups']['14']['qualified']
            elif name == 'k6-wakelat-slow':
                assert status == 1 and not record['selected_passed']
                assert all(rows[f'k6-11-r{i}']['qualified'] for i in range(1, 6))
                group = record['k6_groups']['11']
                assert group['wakelat_p50_samples'] == [26] * 5 and group['wakelat_p50_median_us'] == 26 and group['wakelat_gaps_median'] == 900
                assert not group['wakelat_group_ok'] and not group['qualified']
                assert record['k6_groups']['14']['qualified'] and record['k6_groups']['14']['wakelat_p50_median_us'] == (simulated_wakelat_p50('k6-14-r1') + 25) / 2
            elif name == 'k6-wakelat-gaps':
                assert status == 1 and not record['selected_passed']
                assert all(rows[f'k6-11-r{i}']['qualified'] for i in range(1, 6))
                group = record['k6_groups']['11']
                assert group['wakelat_p50_median_us'] == 16 and group['wakelat_gaps_samples'] == [800] * 5 and group['wakelat_gaps_median'] == 800
                assert not group['wakelat_group_ok'] and not group['qualified']
                assert record['k6_groups']['14']['qualified']
            elif name == 'k6-paired':
                assert status == 0 and record['selected_passed']
                assert record['k6_reference']['name'] == 'simulated-reference' and len(record['k6_reference']['blob_sha256']) == 64
                controls = [row for row in rows.values() if row.get('control')]
                assert sorted(row['id'] for row in controls) == ['k6-11-c1', 'k6-11-c2', 'k6-11-c3', 'k6-14-c1', 'k6-14-c2']
                assert all(row['variant'] == 'core-ref' and row['blob_sha256'] == record['k6_reference']['blob_sha256'] and row['qualified'] for row in controls)
                assert all('/core-ref/lkl-core.bin' in ' '.join(row['command']) for row in controls)
                assert all('/core-ref/' not in ' '.join(row['command']) for row in rows.values() if not row.get('control'))
                assert record['k6_reference']['source_commit'] == commit and record['k6_reference']['source_tree'] == 'build/matrix-pair/core-ref/source'
                assert all(row['command'][row['command'].index('--source-tree') + 1] == 'build/matrix-pair/core-ref/source' for row in controls)
                assert all('--source-tree' not in row['command'] for row in rows.values() if not row.get('control'))
                group = record['k6_groups']['11']
                assert group['qualified'] and group['wakelat_pair_ok'] and group['control_rows'] == ['k6-11-c1', 'k6-11-c2', 'k6-11-c3']
                assert group['wakelat_pair']['pairs'] == 3
                assert 'k6-11-c1' not in group['rows'] and all(g['qualified'] for g in record['k6_groups'].values())
            elif name == 'k6-paired-regression':
                assert status == 1 and not record['selected_passed']
                assert all(rows[f'k6-11-r{i}']['qualified'] and rows[f'k6-11-c{i}']['qualified'] for i in range(1, 4))      # the rows themselves are fine (p50 31 < 40, gaps 400 < 1400)
                group = record['k6_groups']['11']
                assert not group['wakelat_pair_ok'] and not group['qualified'] and group['wakelat_pair']['p50_ratio_median'] > 1.15
                assert record['k6_groups']['14']['qualified']
            elif name == 'failed-production-gate':
                assert status == 1 and rows['k3-production-14']['exit_status'] == 7
                assert rows['k5-network-package-14']['qualified']
                assert rows['k5-network-package-production-14']['status'] == 'blocked'
                assert all(rows[f'k6-14-r{i}']['status'] == 'blocked' for i in range(1, 3))
                assert all(rows[f'k6-11-r{i}']['qualified'] for i in range(1, 31))
            elif name == 'failed-gate':
                assert status == 1 and rows['k3-14']['exit_status'] == 7
                assert rows['k5-network-package-14']['status'] == 'blocked'
                assert all(rows[f'k6-14-r{i}']['status'] == 'blocked' for i in range(1, 3))
                assert rows['k5-socket-14']['qualified']
                assert all(rows[f'k6-11-r{i}']['qualified'] for i in range(1, 6))
            else:
                assert status == 1 and rows['k0-14']['exit_status'] == 0 and not rows['k0-14']['qualified']
                assert rows['k0-14']['panic_detected']
                assert rows['k0-11']['exit_status'] == -9 and rows['k0-11']['timed_out']
            for row in rows.values():
                assert Path(row['ledger']).is_file()
                assert not (Path(row['ledger']).parent / 'source').exists()
            outcomes.append({'case': name, 'exit_status': status, 'matrix': str(options.output),
                             'components': len(rows), 'max_concurrent_slots': backend.max_concurrency})
        # A legacy production-only network row cannot become test evidence.
        resume_backend = SimulatedGuest(drivers, {})
        resume_options = SimpleNamespace(
            driver_sha=commit, blob_pair=pair, pair_name='simulated-pair',
            slots=['1', '2', '3', '4', '5', '6'], components=list(matrix.BASE_COMPONENTS),
            include_k6=True, include_production=True, k6_runs_11=30, component_timeout=30,
            execute=True, dry_run=False, output=output_dir / 'resume-variant-mismatch.json',
            host='kvmhost', resume_record=output_dir / 'full.json')
        with redirect_stdout(io.StringIO()):
            resume_status = matrix.run(resume_options, repository, backend=resume_backend)
        resume_record = json.loads(resume_options.output.read_text())
        assert resume_status == 1 and 'resume blob variant differs' in resume_record['error']
        assert not resume_backend.calls
        outcomes.append({'case': 'resume-variant-mismatch', 'exit_status': resume_status,
                         'matrix': str(resume_options.output), 'vm_actions': 0})
        # Exercise the actual CLI's non-executing backend switch as well.
        plan_path = output_dir / 'dry-run.json'
        command = [sys.executable, str(repository / 'scripts/run-nightly-matrix.py'), '--backend', 'core',
                   '--driver-sha', commit, '--blob-pair', str(pair), '--pair-name', 'simulated-pair',
                   '--slots', '1,2,3,4,5,6', '--full', '--include-production', '--include-k6', '--k6-runs-11', '30',
                   '--dry-run', '--output', str(plan_path)]
        process = subprocess.run(command, capture_output=True, text=True)
        assert process.returncode == 0, process.stderr
        plan = json.loads(plan_path.read_text())
        assert plan['dry_run'] and plan['passed'] is False
        assert plan['required_consecutive_runs'] == 1 and plan['completed_runs'] == 1
        assert len(plan['results']) == 1
        # The wrapper's default is the release smoke: four rows, no K6, one run.
        smoke_plan = output_dir / 'dry-run-default-smoke.json'
        process = subprocess.run([sys.executable, str(repository / 'scripts/run-nightly-matrix.py'), '--backend', 'core', '--driver-sha', commit, '--blob-pair', str(pair),
                                  '--pair-name', 'simulated-pair', '--slots', '1,2,3,4', '--dry-run', '--output', str(smoke_plan)], capture_output=True, text=True)
        assert process.returncode == 0, process.stderr
        default = json.loads(smoke_plan.read_text())
        assert default['required_consecutive_runs'] == 1
        assert [row['id'] for row in default['results'][0]['matrix']['components']] == ['smoke-14', 'smoke-11', 'smoke-11.0', 'smoke-14m']
        planned = plan['results'][0]['matrix']
        assert planned['dry_run'] and len(planned['components']) == 72 + 18 + 30 + 3 and not planned['qualified']
        assert planned['tiers'] == list(matrix.ALL_TIERS) and planned['k6_runs_110'] == 30
        assert planned['includes_production'] and planned['k7_complete_scope']
        expected = matrix.component_plan(matrix.BASE_COMPONENTS, [1, 2, 3, 4, 5, 6], True, 30, True, matrix.ALL_TIERS, 30)
        assert {row['id']: row['variant'] for row in planned['components']} == {
            row['id']: row['variant'] for row in expected}
        assert all(row['status'] == 'planned' and row['exit_status'] is None
                   for row in planned['components'])
        outcomes.append({'case': 'entrypoint-dry-run', 'exit_status': process.returncode, 'matrix': str(plan_path)})
        # The smoke recipe: three K0-pagecache rows and one K0 control through the controller's own entry point (not the nightly wrapper).
        smoke_ids = ['k0-pagecache-14', 'k0-pagecache-11', 'k0-pagecache-11.0', 'k0-11']
        smoke_args = ['--driver-sha', commit, '--blob-pair', str(pair), '--pair-name', 'simulated-pair', '--slots', '1,4',
                      '--components', 'k0,k0-pagecache', '--tiers', '14,11,11.0', '--rows', ','.join(smoke_ids)]
        smoke_path = output_dir / 'smoke-dry-run.json'
        process = subprocess.run([sys.executable, str(repository / 'scripts/kvm-kmod/core_matrix.py'), *smoke_args,
                                  '--output', str(smoke_path), '--dry-run'], capture_output=True, text=True)
        assert process.returncode == 0, process.stderr
        smoke = json.loads(smoke_path.read_text())
        assert smoke['dry_run'] and not smoke['qualified'] and smoke['k7_complete_scope'] is False
        assert smoke['row_subset'] == sorted(smoke_ids) and sorted(row['id'] for row in smoke['components']) == sorted(smoke_ids)
        assert all(row['status'] == 'planned' for row in smoke['components']) and {row['slot'] for row in smoke['components']} == {1, 4}
        by_id = {row['id']: row for row in smoke['components']}
        assert by_id['k0-pagecache-11.0']['command'][1].endswith(matrix.PAGECACHE_DRIVER) and by_id['k0-11']['command'][1].endswith('scripts/core-k0.py')
        assert smoke['drivers'][matrix.PAGECACHE_DRIVER] == hashlib.sha256(drivers[matrix.PAGECACHE_DRIVER]).hexdigest()
        outcomes.append({'case': 'smoke-dry-run', 'exit_status': process.returncode, 'matrix': str(smoke_path)})
        # The release smoke (the nightly wrapper's default): four production rows, one per tier, through the entry point; complete scope, planned only.
        release_args = ['--driver-sha', commit, '--blob-pair', str(pair), '--pair-name', 'simulated-pair', '--slots', '1,4,5,6', '--components', 'smoke',
                        '--tiers', ','.join(matrix.ALL_TIERS), '--include-production']
        release_path = output_dir / 'release-smoke-dry-run.json'
        process = subprocess.run([sys.executable, str(repository / 'scripts/kvm-kmod/core_matrix.py'), *release_args, '--output', str(release_path), '--dry-run'],
                                 capture_output=True, text=True)
        assert process.returncode == 0, process.stderr
        release = json.loads(release_path.read_text())
        assert [row['id'] for row in release['components']] == ['smoke-14', 'smoke-11', 'smoke-11.0', 'smoke-14m'] and release['k7_complete_scope'] is True
        assert [row['slot'] for row in release['components']] == [1, 4, 5, 6] and all(row['command'][1].endswith(matrix.SMOKE_DRIVER) for row in release['components'])
        assert '--profile' in release['components'][3]['command'] and not any('--profile' in row['command'] for row in release['components'][:3])
        outcomes.append({'case': 'release-smoke-dry-run', 'exit_status': process.returncode, 'matrix': str(release_path)})
        for narrower in (['--tiers', '14,11'], ['--rows', 'smoke-14']):
            partial = subprocess.run([sys.executable, str(repository / 'scripts/kvm-kmod/core_matrix.py'), *[a for a in release_args if a not in ('--tiers', ','.join(matrix.ALL_TIERS))],
                                      *narrower, '--output', str(output_dir / 'release-partial.json'), '--dry-run'], capture_output=True, text=True)
            assert partial.returncode == 0 and json.loads((output_dir / 'release-partial.json').read_text())['k7_complete_scope'] is False, partial.stderr
        backend = SimulatedGuest(drivers, {}, rendezvous=True)
        options = SimpleNamespace(driver_sha=commit, blob_pair=pair, pair_name='simulated-pair', slots=['4', '5'], components=['smoke'], include_k6=False,
                                  include_production=True, k6_runs_11=5, component_timeout=30, execute=True, dry_run=False, output=output_dir / 'release-exec.json',
                                  host='kvmhost', tiers=list(matrix.ALL_TIERS), k6_runs_110=0)
        with redirect_stdout(io.StringIO()):
            status = matrix.run(options, repository, backend=backend)
        record = json.loads(options.output.read_text())
        assert status == 0 and record['selected_passed'] and record['simulation'] and not backend.owners and backend.max_concurrency == 2     # two slots: two waves
        assert sorted(row['id'] for row in record['components']) == sorted(['smoke-14', 'smoke-11', 'smoke-11.0', 'smoke-14m'])
        assert all(row['qualified'] and row['exit_status'] == 0 for row in record['components'])
        outcomes.append({'case': 'release-smoke-simulated', 'exit_status': status, 'matrix': str(options.output)})
        refused = subprocess.run([sys.executable, str(repository / 'scripts/run-nightly-matrix.py'), '--backend', 'core', '--driver-sha', commit,
                                  '--blob-pair', str(pair), '--pair-name', 'simulated-pair', '--slots', '1', '--rows', 'k0-14', '--dry-run'],
                                 capture_output=True, text=True)
        assert refused.returncode != 0 and '--rows is a smoke selection' in refused.stderr
        # ... and executed (simulated) it runs exactly those rows, each in its own slot, never claiming the complete scope.
        backend = SimulatedGuest(drivers, {})
        options = SimpleNamespace(driver_sha=commit, blob_pair=pair, pair_name='simulated-pair', slots=['1', '4'],
                                  components=['k0', 'k0-pagecache'], include_k6=False, include_production=False, k6_runs_11=5,
                                  component_timeout=30, execute=True, dry_run=False, output=output_dir / 'smoke-exec.json', host='kvmhost',
                                  tiers=['14', '11', '11.0'], k6_runs_110=0, rows=smoke_ids)
        with redirect_stdout(io.StringIO()):
            status = matrix.run(options, repository, backend=backend)
        record = json.loads(options.output.read_text())
        assert status == 0 and record['selected_passed'] and record['k7_complete_scope'] is False and record['simulation'] and not record['qualified']
        assert sorted(row['id'] for row in record['components']) == sorted(smoke_ids) and not backend.owners
        assert all(row['qualified'] and row['exit_status'] == 0 for row in record['components'])
        outcomes.append({'case': 'smoke-subset-simulated', 'exit_status': status, 'matrix': str(options.output)})
    result = {'passed': True, 'simulation': True, 'real_guest_executed': False,
              'driver_commit': commit, 'cases': outcomes, 'provenance_cases': provenance_cases}
    args.output.parent.mkdir(parents=True, exist_ok=True)
    args.output.write_text(json.dumps(result, indent=2) + '\n')
    print(json.dumps(result))
    return 0


if __name__ == '__main__':
    sys.exit(main())
