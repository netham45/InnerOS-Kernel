"""K7 scheduling over explicitly assigned disposable slots and frozen drivers."""

import concurrent.futures
from contextlib import ExitStack
from datetime import datetime, timezone
import fcntl
import hashlib
import importlib.util
import json
import os
from pathlib import Path
import shutil
import signal
import subprocess
import sys
import tarfile
import tempfile
import threading
import time
from vm_key import resolve_ssh_key
from k6_parallel import (dispatch as dispatch_k6, parallel_rows, K6_DRIVER_FLAGS,
                         K6_RUN_BUDGET_SECONDS, K6_STALL_TIMEOUT_SECONDS, K6_INIT_TIMEOUT_SECONDS)
from matrix_resume import collect_completed
from recovery_budget import STOP_BUDGET_SECONDS

PRODUCTION_COMPONENTS = ('k0', 'k2', 'k3', 'k4', 'k5-tty-pty', 'k5-socket',
                         'k5-rfb', 'k5-network-package')

# K0-pagecache: the cache-filled BOOT gate (scripts/kvm-kmod/pagecache_boot.py), production blob, one row per tier (never on the 14m memguard kernel).
PAGECACHE_DRIVER = 'scripts/kvm-kmod/pagecache_boot.py'
ROOT_SHA = '4d43fde7f74e31cddcf1203d850d004d7792cfe603b6de1270eae731712c76c6'
BASE_COMPONENTS = ('k0', 'k0-pagecache', 'k1', 'k1-production', 'k2', 'k3', 'k4', 'k5-tty-pty',
                   'k5-socket', 'k5-rfb', 'k5-network-package')
# The release SMOKE (scripts/core-smoke.py): one VM and one setup per tier, the K0-K5 essentials in a few boots, PRODUCTION blob only.  It is the default formal matrix; the per-gate rows
# above (BASE_COMPONENTS, K6) stay runnable on demand (--full, --include-k6).
SMOKE_COMPONENTS = ('smoke',)
SMOKE_DRIVER = 'scripts/core-smoke.py'
DRIVERS = (*(f'scripts/core-k{number}.py' for number in range(7)), PAGECACHE_DRIVER, SMOKE_DRIVER)
ALL_TIERS = ('14', '11', '11.0', '14m')
DEFAULT_TIERS = ('14', '11', '14m')


def k6_tier_requirements(runs_11, runs_110=0, runs_14=2):
    """The independent K6 rows each tier must contribute (tiers with 0 rows are not part of the matrix)."""
    return {tier: count for tier, count in (('11', runs_11), ('11.0', runs_110), ('14', runs_14)) if count}


def csv(value):
    return value.split(',')


def add_arguments(parser):
    parser.add_argument('--backend', choices=('legacy', 'core'), default='legacy')
    parser.add_argument('--driver-sha', help='core: immutable git commit containing drivers AND harness')
    parser.add_argument('--blob-pair', type=Path, help='core: production export directory; its -test sibling is the test export')
    parser.add_argument('--pair-name', help='core: human-readable identity of that exact blob pair')
    parser.add_argument('--slots', type=csv, help='core: comma-separated slots explicitly assigned by the coordinator')
    parser.add_argument('--defer-slots', type=csv, default=[], help='core: assigned slots admitted only after SIGUSR1 to the recorded matrix_pid')
    parser.add_argument('--components', type=csv, default=list(BASE_COMPONENTS), help='core: selected components, comma-separated')
    parser.add_argument('--rows', type=csv, default=None,
                        help='core: run only these planned row ids (a non-formal smoke selection: never k7_complete_scope, rejected by the nightly wrapper)')
    parser.add_argument('--include-production', action='store_true',
                        help='core: qualify K0–K5 against both sealed blob variants')
    parser.add_argument('--include-k6', action='store_true', help='core: independent single-run K6 rows (five 11.4, two 14.4)')
    parser.add_argument('--k6-runs-11', type=int, default=5, help='core: independent required K6 rows on 11.4')
    parser.add_argument('--tiers', type=csv, default=list(DEFAULT_TIERS),
                        help='core: tiers whose K0-K5 rows are planned, comma-separated from ' + ','.join(ALL_TIERS) +
                             ' (11.0 = stock FreeBSD 11.0, KABI 11: the SAME sealed blob pair as the other tiers)')
    parser.add_argument('--k6-runs-110', type=int, default=0, help='core: independent required K6 rows on stock 11.0 (0 = none; requires 11.0 in --tiers)')
    parser.add_argument('--k6-reference-pair', type=Path,
                        help='core: PAIRED-CONTROL K6: a production blob directory (the last qualified pair\'s core/, with its bundle/) measured by one control row k6-<tier>-c<n> after every candidate row; '
                             'the wake-latency gate then compares candidate with reference rows measured minutes apart under the same host load')
    parser.add_argument('--k6-reference-name', help='core: human-readable identity of --k6-reference-pair')
    parser.add_argument('--k6-reference-source', metavar='COMMIT',
                        help='core: the commit --k6-reference-pair was built from; its kmod/lkl_loader and tools/lklctl are frozen next to the reference blob and the control rows build the loader from THEM '
                             '(a loader from the candidate commit against the reference blob is a mismatched ABI pair)')
    parser.add_argument('--k6-driver-sha-file', type=Path,
                        help='core: defer K6 until SIGUSR2, then read committed driver/budget receipt JSON')
    parser.add_argument('--resume-record', type=Path, help='core: reuse validated terminal baseline evidence, never retry it')
    parser.add_argument('--k6-extra-slots-file', type=Path, help='core: explicit reset handoffs of slots 5/6; SIGUSR2 rereads this JSON')
    parser.add_argument('--component-timeout', type=int, default=14400,
                        help='core: component wall deadline, plus frozen harness recovery budget (seconds)')
    parser.add_argument('--output', type=Path, help='core: single matrix JSON output')
    parser.add_argument('--execute', action='store_true', help='core only: use the assigned VMs (default is a non-executing plan)')
    parser.add_argument('--dry-run', action='store_true', help='core: explicitly request the non-executing plan')


def digest(path):
    with Path(path).open('rb') as stream:
        return hashlib.file_digest(stream, 'sha256').hexdigest()


def git(repo, *arguments):
    return subprocess.check_output(['git', *arguments], cwd=repo)


def resolve_commit(repo, revision):
    return git(repo, 'rev-parse', '--verify', revision + '^{commit}').decode().strip()


def component_plan(components, slots, include_k6=False, k6_runs_11=5, include_production=False, tiers=DEFAULT_TIERS, k6_runs_110=0, k6_controls=False):
    names = list(components)
    if include_k6 and 'k6' not in names:
        names.append('k6')
    if include_production and 'k1' in names and 'k1-production' not in names:
        names.append('k1-production')
    allowed = (*BASE_COMPONENTS, 'k6', *SMOKE_COMPONENTS)
    if 'smoke' in names and names != ['smoke']:
        raise ValueError('the smoke component is the whole release check: it cannot be combined with other components')
    if not names or len(set(names)) != len(names) or any(name not in allowed for name in names):
        raise ValueError('components must be distinct names from ' + ','.join(allowed))
    tiers = tuple(tiers)
    if not tiers or len(set(tiers)) != len(tiers) or any(tier not in ALL_TIERS for tier in tiers):
        raise ValueError('tiers must be distinct names from ' + ','.join(ALL_TIERS))
    if (k6_runs_110 > 0) != ('11.0' in tiers and include_k6):
        raise ValueError('11.0 K6 rows (--k6-runs-110 > 0) are required exactly when 11.0 is a planned tier with K6')
    if names == ['smoke']:
        if include_k6:
            raise ValueError('K6 rows are not part of the smoke; run --full --include-k6')
        smoke = [dict(id='smoke-' + tier, component='smoke', tier=tier, phase=1, variant='core', blob_qualification='production', production=True) for tier in tiers]
        for index, row in enumerate(smoke):
            row['slot'] = slots[index % len(slots)]
        return smoke
    rows = []
    for tier in tiers:
        for name in names:
            if name == 'k6':
                continue
            if tier == '14m' and name not in ('k0', 'k1', 'k1-production'):
                continue
            phase = 0 if name in ('k0', 'k0-pagecache', 'k1', 'k1-production') else 1 if name in ('k2', 'k3', 'k4') else 3 if name == 'k6' else 2
            variant = 'core' if name in ('k1-production', 'k0-pagecache') or (
                name == 'k5-network-package' and not include_production) else 'core-test'
            row = dict(id=name + '-' + tier, component=name, tier=tier, phase=phase, variant=variant,
                       blob_qualification='production' if variant == 'core' else 'test')
            rows.append(row)
            if include_production and name in PRODUCTION_COMPONENTS:
                rows.append(dict(row, id=name + '-production-' + tier, variant='core',
                                 production=True, blob_qualification='production'))
    rows.sort(key=lambda row: row['phase'])
    for index, row in enumerate(rows):
        row['slot'] = slots[index % len(slots)]
    if 'k6' in names:
        rows.extend(parallel_rows(slots, runs_11=k6_runs_11, runs_110=k6_runs_110, controls=k6_controls))
    return rows


def select_rows(rows, ids, slots):
    """The planned rows named by `ids`, in plan order, spread over `slots` again (a subset is a smoke selection, never a complete scope)."""
    wanted = list(ids)
    known = {row['id'] for row in rows}
    if not wanted or len(set(wanted)) != len(wanted) or any(name not in known for name in wanted):
        raise ValueError('--rows must be distinct ids of planned rows: unknown ' + ','.join(sorted(set(wanted) - known)))
    chosen = [dict(row) for row in rows if row['id'] in set(wanted)]
    for index, row in enumerate(chosen):
        row['slot'] = slots[index % len(slots)]
    return chosen


def freeze_pair(pair, directory, name):
    """Bank inputs before scheduling; no component follows a mutable published path."""
    directory.mkdir(parents=True)
    result = {'name': name, 'input': str(pair), 'variants': {}}
    source_identities = []
    build_input_identities = []
    for variant in ('core', 'core-test'):
        origin = pair if variant == 'core' else pair.with_name(pair.name + '-test')
        target = directory / variant
        target.mkdir()
        shutil.copy2(origin / 'lkl-core.bin', target / 'lkl-core.bin')
        shutil.copytree(origin / 'bundle', target / 'bundle')
        data = (target / 'lkl-core.bin').read_bytes()
        if len(data) < 24 or int.from_bytes(data[:8], 'little') != 0x0045524F434C4B4C:
            raise ValueError(variant + ': invalid blob magic')
        if bool(int.from_bytes(data[16:20], 'little') & 1) != (variant == 'core-test'):
            raise ValueError(variant + ': wrong production/test mode')
        manifest = json.loads((target / 'bundle/manifest.json').read_text())
        sha = digest(target / 'lkl-core.bin')
        if manifest['blob_sha256'] != sha:
            raise ValueError(variant + ': bundle belongs to a different blob')
        expected = dict(manifest['files'])
        addendum = target / 'bundle/addendum.json'
        if addendum.exists():
            for filename, value in json.loads(addendum.read_text())['files'].items():
                if filename in expected and expected[filename] != value:
                    raise ValueError(variant + ': conflicting addendum file ' + filename)
                expected[filename] = value
        for filename, value in expected.items():
            path = (target / 'bundle' / filename).resolve()
            if not path.is_relative_to((target / 'bundle').resolve()) or digest(path) != value:
                raise ValueError(variant + ': bundle file mismatch ' + filename)
        source = manifest.get('source', {})
        identity = source.get('snapshot_sha256') or source.get('dirty_sha256')
        source_identities.append(identity)
        variant_record = {'blob_sha256': sha, 'manifest': manifest}
        detached = origin.with_name(origin.name + '.build-inputs.json')
        if detached.exists():
            banked = target / 'build-inputs.json'
            shutil.copy2(detached, banked)
            proof = json.loads(banked.read_text())
            if proof.get('format') == 'core-published-build-inputs-v1':
                artifact = proof
                format_name = proof.get('build_inputs_format')
                expected_format = 'source-scopes-content-v1'
            else:
                artifact = proof.get('artifact', {})
                format_name = proof.get('digest_format')
                expected_format = 'sha256-canonical-path-kind-executable-content-v1'
            if artifact.get('blob_sha256') != sha:
                raise ValueError(variant + ': detached build inputs belong to a different blob')
            if artifact.get('bundle_manifest_sha256') != digest(target / 'bundle/manifest.json'):
                raise ValueError(variant + ': detached build inputs bind a different bundle manifest')
            scoped = proof.get('build_inputs_sha256')
            if (format_name != expected_format
                    or not isinstance(scoped, str) or len(scoped) != 64
                    or any(character not in '0123456789abcdef' for character in scoped)):
                raise ValueError(variant + ': invalid detached build-input identity')
            build_input_identities.append((format_name, scoped))
            variant_record['build_inputs_proof'] = {
                'path': str(banked), 'sha256': digest(banked),
                'build_inputs_sha256': scoped, 'digest_format': format_name,
            }
        else:
            build_input_identities.append(None)
        result['variants'][variant] = variant_record
    if any(build_input_identities):
        if build_input_identities[0] != build_input_identities[1]:
            raise ValueError('production and test blobs have different or missing detached build inputs')
        result['source_identity'] = {
            'kind': 'scoped_build_inputs', 'digest_format': build_input_identities[0][0],
            'sha256': build_input_identities[0][1],
        }
    else:
        if not source_identities[0] or source_identities[0] != source_identities[1]:
            raise ValueError('production and test blobs have different or missing source snapshots')
        result['source_identity'] = {'kind': 'whole_tree_source', 'sha256': source_identities[0]}
    for path in directory.rglob('*'):
        if path.is_file():
            path.chmod(path.stat().st_mode & ~0o222)
    return result


def freeze_archive(repo, commit, archive):
    subprocess.run(['git', 'archive', '--format=tar', '--output=' + str(archive), commit], cwd=repo, check=True)
    # Drivers are fetched explicitly with git show, independently of archive
    # extraction. These exact bytes, not a working-tree copy, are executed.
    return {name: git(repo, 'show', commit + ':' + name) for name in DRIVERS
            if name not in ('scripts/core-k6.py', SMOKE_DRIVER) or subprocess.run(
                ['git', 'cat-file', '-e', commit + ':' + name], cwd=repo,
                stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL).returncode == 0}


def writable_directories(directory):
    for current, unused_dirs, unused_files in os.walk(directory):
        path = Path(current)
        path.chmod(path.stat().st_mode | 0o700)


def remove_source_tree(directory):
    if directory.exists():
        writable_directories(directory)
        shutil.rmtree(directory)


def freeze_source(repo, commit, directory):
    """One immutable extraction per SHA for the entire matrix."""
    directory.mkdir(parents=True)
    archive = directory.parent / 'source.tar'
    try:
        drivers = freeze_archive(repo, commit, archive)
        archive_sha = digest(archive)
        with tarfile.open(archive) as source:
            source.extractall(directory, filter='data')
        for filename, content in drivers.items():
            destination = directory / filename
            destination.parent.mkdir(parents=True, exist_ok=True)
            destination.write_bytes(content)
        for current, dirs, files in os.walk(directory, topdown=False):
            for filename in files:
                path = Path(current) / filename
                if not path.is_symlink():
                    path.chmod(path.stat().st_mode & ~0o222)
            Path(current).chmod(Path(current).stat().st_mode & ~0o222)
        return drivers, archive_sha
    finally:
        archive.unlink(missing_ok=True)


REFERENCE_SOURCE_TREE = 'build/matrix-pair/core-ref/source'     # repo-relative inside every row's source copy (prepare_source links build/matrix-pair there)
REFERENCE_SOURCE_PATHS = ('kmod/lkl_loader', 'tools/lklctl')


def freeze_reference_source(repo, commit, target):
    """The loader module and lklctl of the commit the reference blob was built from (git archive: exact committed bytes), read-only next to the blob.  The control rows run
    core-k6.py --source-tree on it, so the module they kldload matches the reference blob's ABI.  Returns (full commit, sha256 over the sorted file digests)."""
    full = resolve_commit(repo, commit)
    source = target / 'source'
    source.mkdir()
    archive = target / 'source.tar'
    subprocess.run(['git', 'archive', '--format=tar', '--output=' + str(archive), full, *REFERENCE_SOURCE_PATHS], cwd=repo, check=True)
    try:
        with tarfile.open(archive) as bundle:
            bundle.extractall(source, filter='data')
    finally:
        archive.unlink(missing_ok=True)
    if not (source / 'kmod/lkl_loader').is_dir() or not (source / 'tools/lklctl').is_dir():
        raise ValueError('core-ref: commit ' + full + ' has no kmod/lkl_loader or tools/lklctl')
    listing = hashlib.sha256()
    for path in sorted(item for item in source.rglob('*') if item.is_file()):
        listing.update((str(path.relative_to(source)) + ' ' + digest(path) + '\n').encode())
    return full, listing.hexdigest()


def freeze_reference(reference, directory, name, repo=None, source_commit=None):
    """Bank the PAIRED-CONTROL reference production blob next to the candidate pair (variant core-ref): same checks as a production variant of freeze_pair (magic, production mode, the bundle
    manifest names this blob, every bundle file matches its recorded digest).  The reference is a previously qualified pair's core/ directory (lkl-core.bin + bundle/)."""
    target = directory / 'core-ref'
    target.mkdir()
    shutil.copy2(reference / 'lkl-core.bin', target / 'lkl-core.bin')
    shutil.copytree(reference / 'bundle', target / 'bundle')
    data = (target / 'lkl-core.bin').read_bytes()
    if len(data) < 24 or int.from_bytes(data[:8], 'little') != 0x0045524F434C4B4C:
        raise ValueError('core-ref: invalid blob magic')
    if int.from_bytes(data[16:20], 'little') & 1:
        raise ValueError('core-ref: the reference must be a production blob')
    manifest = json.loads((target / 'bundle/manifest.json').read_text())
    sha = digest(target / 'lkl-core.bin')
    if manifest['blob_sha256'] != sha:
        raise ValueError('core-ref: bundle belongs to a different blob')
    expected = dict(manifest['files'])
    addendum = target / 'bundle/addendum.json'
    if addendum.exists():
        for filename, value in json.loads(addendum.read_text())['files'].items():
            if filename in expected and expected[filename] != value:
                raise ValueError('core-ref: conflicting addendum file ' + filename)
            expected[filename] = value
    for filename, value in expected.items():
        path = (target / 'bundle' / filename).resolve()
        if not path.is_relative_to((target / 'bundle').resolve()) or digest(path) != value:
            raise ValueError('core-ref: bundle file mismatch ' + filename)
    frozen = {'name': name, 'input': str(reference), 'blob_sha256': sha, 'manifest': manifest}
    if source_commit:
        commit, listing = freeze_reference_source(repo, source_commit, target)
        frozen.update(source_commit=commit, source_tree=REFERENCE_SOURCE_TREE, source_sha256=listing)
    return frozen


def prepare_source(shared, directory, pair):
    # Hardlinks preserve each committed file's inode and readonly bytes. Only
    # directory entries are per-component; ROOT/build and ROOT/artifacts are
    # private because the committed drivers intentionally write there.
    def scratch_inputs(path, names):
        return [name for name in ('build', 'artifacts') if name in names] if Path(path) == shared else []
    shutil.copytree(shared, directory, copy_function=os.link, symlinks=True, ignore=scratch_inputs)
    writable_directories(directory)
    destination = directory / 'build/matrix-pair'
    destination.parent.mkdir(parents=True, exist_ok=True)
    shutil.copytree(pair, destination, copy_function=os.link)
    (directory / 'artifacts').mkdir()


def driver_command(row, source, ledger, run_id):
    name = row['component']
    stage = name.split('-', 1)[0]
    driver = PAGECACHE_DRIVER if name == 'k0-pagecache' else SMOKE_DRIVER if name == 'smoke' else 'scripts/core-' + stage + '.py'
    command = [sys.executable, str(source / driver)]
    if name.startswith('k5-'):
        command.append(name[3:])
    blob = source / 'build/matrix-pair' / row['variant'] / 'lkl-core.bin'
    command += ['--slot', str(row['slot']), '--tier', row['tier'], '--blob', str(blob), '--output', str(ledger)]
    if row.get('source_tree'):
        command += ['--source-tree', row['source_tree']]          # control rows: the reference commit's loader + lklctl (freeze_reference_source)
    if name == 'k0':
        command += ['--blob-kind', 'core', '--abi-headers', str(blob.parent / 'bundle/core/include')]
    if stage == 'k1':
        command += ['--root-sha256', ROOT_SHA]
    if name == 'k1-production':
        command.append('--production')
    if row['tier'] == '14m' and stage == 'k1':
        command.append('--memguard')
    if name == 'smoke' and row['tier'] == '14m':
        command += ['--profile', 'memguard']          # the only MEMGUARD kernel: K0, K2, lifecycle and the stock-PID-1 boot
    if name == 'k6':
        command += ['--execute', '--allow-pid1', *K6_DRIVER_FLAGS, '--run-id', run_id]
    return command


def json_lines(text):
    rows = []
    for line in text.splitlines():
        try:
            row = json.loads(line)
        except ValueError:
            continue
        if isinstance(row, dict):
            rows.append(row)
    return rows


def has_flag(value, key):
    if isinstance(value, dict):
        return value.get(key) is True or any(has_flag(child, key) for child in value.values())
    if isinstance(value, list):
        return any(has_flag(child, key) for child in value)
    return False


def mark_recovered_qmp_quit(records):
    """A `reset`/`down` whose QMP quit got no answer but whose shutdown then succeeded (exit 0, stopped, no timeout of its own) is a SUCCESSFUL stop: the
    unanswered QMP socket is the reason the shutdown fell through to the next phase, not a failed action.  has_flag() scans nested records, so the phase's
    `timed_out` failed a row whose K6 run had qualified (matrix #6 k6-14-r1, 1 of ~370 resets).  The flag is kept as `timed_out_recovered`, and the number of recoveries is
    returned: control() records it as a WARNING of the action, the row and the matrix summary (an unresponsive QMP is worth seeing).  A reset must also report overlay_reset;
    the reset's own timed_out (and a shutdown that did not stop) still fail."""
    recovered = 0
    for record in records:
        shutdown = record.get('shutdown') if isinstance(record, dict) else None
        if (not isinstance(shutdown, dict) or shutdown.get('stopped') is not True or shutdown.get('timed_out') is True
                or record.get('exit_status') != 0 or record.get('timed_out') is True
                or (record.get('command') == 'reset' and record.get('overlay_reset') is not True)):
            continue
        for phase in shutdown.get('phases') or []:
            if isinstance(phase, dict) and phase.get('operation') == 'qmp_quit' and phase.get('timed_out') is True:
                phase['timed_out'] = False
                phase['timed_out_recovered'] = True
                recovered += 1
    return recovered


def run_process(command, *, cwd, timeout, log, env):
    started = time.monotonic()
    with log.open('w') as output:
        process = subprocess.Popen(command, cwd=cwd, stdout=output, stderr=subprocess.STDOUT,
                                   env=env, start_new_session=True)
        timed_out = False
        try:
            process.wait(timeout=timeout)
        except subprocess.TimeoutExpired:
            timed_out = True
            try:
                os.killpg(process.pid, signal.SIGKILL)
            except ProcessLookupError:
                pass
            process.wait()
    return {'exit_status': process.returncode, 'timed_out': timed_out,
            'elapsed_seconds': time.monotonic() - started, 'log': str(log)}


def host_load_sample(host, runner=subprocess.run):
    """Contention record for a row: the workstation's and the VM host's /proc/loadavg (1/5/15 min, runnable/total) and the number of qemu guests running on
    the VM host (the matrix's own slots plus any stray one).  A perf gate (wakelat p50) is only meaningful next to this: a fully subscribed VM host fails it
    with a correct core.  Never fails a row: an unreachable host is recorded as an error string."""
    def parse(text):
        fields = text.split()
        runnable, total = fields[3].split('/')
        return {'loadavg': [float(value) for value in fields[:3]], 'runnable': int(runnable), 'tasks': int(total)}
    sample = {}
    try:
        sample['workstation'] = parse(Path('/proc/loadavg').read_text())
    except (OSError, ValueError, IndexError) as error:
        sample['workstation'] = {'error': str(error)}
    try:
        done = runner(['ssh', '-o', 'BatchMode=yes', '-o', 'ConnectTimeout=5', host, 'cat /proc/loadavg; pgrep -fc "^[q]emu-system"; nproc'],
                      capture_output=True, text=True, timeout=15)
        if done.returncode != 0:                 # the remote shell's status is that of its last command (nproc): nonzero = ssh or the host failed, whatever partial text came back
            raise ValueError('ssh %s exited %d: %s' % (host, done.returncode, (done.stderr or '').strip()[:200]))
        lines = done.stdout.strip().splitlines()
        sample[host] = {**parse(lines[0]), 'qemu_guests': int(lines[1]), 'cpus': int(lines[2])}
    except (OSError, ValueError, IndexError, subprocess.SubprocessError) as error:
        sample[host] = {'error': str(error)}
    return sample


class NativeBackend:
    simulation = False

    def __init__(self, args, environment):
        self.args = args
        self.environment = environment

    def recovery_budget(self, source):
        remote = (source / 'scripts/kvm-kmod/remote.py').read_text()
        if any(token not in remote for token in ('boottime_before', 'boottime_after', 'new_vmcores', 'qmp_reset_events')):
            raise ValueError('driver commit lacks boot-time/vmcore/QMP panic recovery; commit the verified harness first')
        path = source / 'scripts/kvm-kmod/recovery_budget.py'
        spec = importlib.util.spec_from_file_location('matrix_frozen_recovery_budget', path)
        module = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(module)
        return module.RUN_RECOVERY_BUDGET_SECONDS

    def control(self, source, row, action, extra, directory, budget, *, deadline=None):
        command = [sys.executable, str(source / 'scripts/kvm-kmod.py'), action,
                   '--slot', str(row['slot']), '--host', self.args.host, *extra]
        timeout = 600 + budget
        if deadline is not None:
            timeout = min(STOP_BUDGET_SECONDS if action == 'reset' else timeout, deadline - time.monotonic())
            if timeout <= 0:
                raise RuntimeError('K6 total wall budget exhausted before ' + action)
        result = run_process(command, cwd=source, timeout=timeout,
                             log=directory / (action + '-' + str(time.time_ns()) + '.log'), env=self.environment)
        records = json_lines(Path(result['log']).read_text(errors='replace'))
        recovered = mark_recovered_qmp_quit(records) if action in ('reset', 'down') else 0
        result.update(action=action, command=command, records=records)
        if recovered:
            result['warnings'] = ['qmp_quit_timeout_recovered'] * recovered
        result['ok'] = (result['exit_status'] == 0 and not result['timed_out']
                        and bool(records) and records[-1].get('exit_status') == 0
                        and not any(has_flag(records, key) for key in ('panic_detected', 'timed_out', 'witness_detected', 'assertion_detected')))
        return result

    def driver(self, command, source, directory, budget, *, timeout=None):
        return run_process(command, cwd=source, timeout=timeout if timeout is not None else self.args.component_timeout + budget,
                           log=directory / 'driver.log', env=self.environment)

    def host_load(self):
        return host_load_sample(self.args.host)


def capture_failure(source, row, directory, backend, budget, deadline):
    """Bound live, non-destructive diagnostics before the outer reset."""
    directory.mkdir(parents=True, exist_ok=True)
    capture_deadline = time.monotonic() + STOP_BUDGET_SECONDS
    if deadline is not None:
        capture_deadline = min(capture_deadline, deadline - STOP_BUDGET_SECONDS)
    script = """set -u
ctl=/home/builder/lkl-kernel/tools/lklctl/lklctl
failed=0
capture() {
  name=$1; shift
  printf '\\nDIAG_CAPTURE %s\\n' "$name"
  timeout -s KILL 4 "$@"
  status=$?
  printf '\\nDIAG_CAPTURE_EXIT %s %s\\n' "$name" "$status"
  [ "$status" -eq 0 ] || failed=1
}
capture ring "$ctl" logs
capture console "$ctl" console read-out
capture core "$ctl" snapshot core
capture tasks "$ctl" snapshot tasks
capture census "$ctl" snapshot census
capture procstat procstat -kka
exit "$failed"
"""
    try:
        if capture_deadline <= time.monotonic():
            raise RuntimeError('no diagnostic time remains inside the K6 total budget')
        result = backend.control(source, row, 'run', ['--timeout', '30', '--', script],
                                 directory, budget, deadline=capture_deadline)
    except (OSError, RuntimeError, subprocess.SubprocessError) as error:
        result = dict(exit_status=None, ok=False, error=str(error), action='run')
    (directory / 'capture.json').write_text(json.dumps(result, indent=2) + '\n')
    return result


def execute_component(row, *, directory, shared_source, drivers, pair, backend, run_id):
    directory.mkdir()
    ledger = directory / 'driver.jsonl'
    ledger.touch()
    source = directory / 'source'
    result = {**row, 'exit_status': None, 'timed_out': False, 'qualified': False,
              'ledger': str(ledger), 'actions': [], 'driver_sha256': {name: hashlib.sha256(data).hexdigest()
                                                                for name, data in drivers.items()}}
    budget = None
    started = time.monotonic()
    sampler = getattr(backend, 'host_load', None)
    host_load = {'start': sampler() if sampler is not None else None}
    deadline = started + K6_RUN_BUDGET_SECONDS if row['component'] == 'k6' else None
    cleanup_reserve = 3 * STOP_BUDGET_SECONDS
    def control(action, arguments):
        kwargs = dict(deadline=deadline) if deadline is not None else {}
        return backend.control(source, row, action, arguments, directory, budget, **kwargs)
    try:
        prepare_source(shared_source, source, pair)
        if row['component'] == 'k6' and row.get('driver_commit') != row.get('source_commit'):
            # Replace this private hardlink, never mutate the shared source inode.
            path = source / 'scripts/core-k6.py'
            path.unlink()
            path.write_bytes(drivers['scripts/core-k6.py'])
            path.chmod(0o444)
        budget = backend.recovery_budget(source)
        result['recovery_budget_seconds'] = budget
        command = driver_command(row, source, ledger, run_id + '-' + row['id'])
        result['command'] = command
        prerequisites = (('reset', []),)
        if row['component'] not in ('k6', 'smoke') and not row['component'].startswith('k5-'):      # k6, k5-* and the smoke own their up/staging and forwarding
            prerequisites += (('up', ['--tier', row['tier'], '--timeout', '600']),
                              ('stage-inputs', ['--timeout', '600']))
        for action, arguments in prerequisites:
            observed = control(action, arguments)
            result['actions'].append(observed)
            with ledger.open('a') as output:
                output.write(json.dumps(dict(kind='matrix_harness', **observed)) + '\n')
            if not observed['ok']:
                raise RuntimeError('component prerequisite failed: ' + action)
        if row['tier'] == '14m' and row['component'] != 'smoke':          # the smoke brings its own VM up: its memguard profile verifies the kernel itself
            check = 'test "$(uname -i)" = KLKLMEMGUARD && test "$(sysctl -n vm.memguard.desc)" = lkl && sysctl -n kern.conftxt'
            observed = control('run', ['--timeout', '60', '--', check])
            result['actions'].append(observed)
            with ledger.open('a') as output:
                output.write(json.dumps(dict(kind='matrix_harness', **observed)) + '\n')
            if not observed['ok']:
                raise RuntimeError('sealed14m kernel/descriptor verification failed')
        driver_kwargs = {}
        if deadline is not None:
            available = deadline - time.monotonic() - cleanup_reserve
            result.update(wall_timeout_seconds=K6_RUN_BUDGET_SECONDS, cleanup_reserve_seconds=cleanup_reserve,
                          driver_wall_timeout_seconds=max(0, available))
            if available <= 0:
                raise RuntimeError('K6 total wall budget exhausted before driver')
            driver_kwargs['timeout'] = available
        observed = backend.driver(command, source, directory, budget, **driver_kwargs)
        result.update(observed)
        records = json_lines(ledger.read_text(errors='replace')) if ledger.exists() else []
        summaries = [record for record in records if record.get('kind') == 'summary']
        result['summary'] = summaries[-1] if summaries else None
        result['summaries'] = summaries
        result['summary_count'] = len(summaries)
        result['timed_out'] = observed['timed_out'] or has_flag(records, 'timed_out')
        result['panic_detected'] = has_flag(records, 'panic_detected')
        result['dead_detected'] = has_flag(records, 'dead_detected')
        result['qualified'] = (observed['exit_status'] == 0 and not result['timed_out']
                               and not result['panic_detected'] and not result['dead_detected'] and bool(summaries)
                               and all(summary.get('qualified') is True for summary in summaries)
                               and not any(has_flag(records, key) for key in ('witness_detected', 'assertion_detected')))
        if row['component'] == 'k6':
            result['qualified'] = result['qualified'] and len(summaries) == 1
    except (OSError, ValueError, KeyError, RuntimeError, subprocess.SubprocessError, tarfile.TarError) as error:
        result['error'] = str(error)
        result['qualified'] = False
    finally:
        if budget is not None:
            if not result['qualified']:
                capture_directory = directory / 'driver-artifacts' / 'failure-capture'
                result['failure_capture_path'] = str(capture_directory)
                try:
                    result['failure_capture'] = capture_failure(source, row, capture_directory, backend, budget, deadline)
                    result['actions'].append(result['failure_capture'])
                except OSError as error:
                    result['failure_capture_error'] = str(error)
            try:
                observed = control('reset', [])
                result['actions'].append(observed)
                with ledger.open('a') as output:
                    output.write(json.dumps(dict(kind='matrix_harness', **observed)) + '\n')
                result['qualified'] = result['qualified'] and observed['ok']
            except (OSError, RuntimeError, subprocess.SubprocessError) as error:
                result['cleanup_error'] = str(error)
                result['qualified'] = False
        result['warnings'] = [warning for action in result['actions'] if isinstance(action, dict) for warning in action.get('warnings', [])]
        result['timed_out'] = result['timed_out'] or any(has_flag(action, 'timed_out') for action in result['actions'])
        result['panic_detected'] = result.get('panic_detected', False) or any(has_flag(action, 'panic_detected') for action in result['actions'])
        result['qualified'] = result['qualified'] and not result['timed_out'] and not result['panic_detected']
        # Preserve generated evidence, not duplicate committed source or probe
        # disks. The source is reconstructible from the recorded commit/SHA.
        try:
            artifacts = source / 'artifacts'
            if artifacts.exists():
                bank = directory / 'driver-artifacts'
                bank.mkdir(exist_ok=True)
                artifacts.rename(bank / 'source-artifacts')
                result['generated_artifacts'] = str(bank / 'source-artifacts')
            remove_source_tree(source)
            result['source_view_removed'] = True
        except OSError as error:
            result['source_cleanup_error'] = str(error)
            result['qualified'] = False
        result['row_elapsed_seconds'] = round(time.monotonic() - started, 3)
        host_load['end'] = sampler() if sampler is not None else None
        result['host_load'] = host_load
        if deadline is not None:
            result['budget_exceeded'] = time.monotonic() >= deadline or result['timed_out']
            result['qualified'] = result['qualified'] and not result['budget_exceeded']
            result['matrix_summary'] = dict(kind='matrix_k6_summary', qualified=result['qualified'],
                                          driver_summary_count=result.get('summary_count', 0),
                                          budget_exceeded=result['budget_exceeded'],
                                          exit_status=result['exit_status'])
        with ledger.open('a') as output:
            output.write(json.dumps(dict(kind='matrix_component', **result)) + '\n')
        (directory / 'result.json').write_text(json.dumps(result, indent=2) + '\n')
    return result


def save(path, record):
    path.parent.mkdir(parents=True, exist_ok=True)
    temporary = path.with_name(path.name + '.tmp')
    temporary.write_text(json.dumps(record, indent=2) + '\n')
    temporary.replace(path)


K6_WAKELAT_GROUP_P50_US = 22     # median of a tier's per-row wakelat_prof p50 (rows today 13-21 us, pre-fix wake path 25-30 us)
K6_WAKELAT_GROUP_MIN_N = 1000    # median of a tier's per-row wakelat_prof valid-sample count n (of 1500); a row only has to reach k6_probes.K6_WAKELAT_MIN_N (300): a loaded VM host leaves single rows at 748-806
K6_MEASURABLE_LOAD = 14          # kvmhost CPU count when a load sample does not carry it; above it the absolute wake-latency numbers measure the host, not the blob
K6_ABSOLUTE_MIN_ROWS = 5         # with a paired control the absolute medians are enforced only when this many rows ran at a measurable load
K6_PAIR_GAPS_RATIO = 1.5         # median over the tier of (cand gaps + 10) / (ref gaps + 10) of the CROSS-CPU phase (wakelat_prof x_waker_gaps; same-CPU gaps only when neither row has a cross-CPU phase)
K6_PAIR_P50_RATIO = 1.15         # median candidate p50 / reference p50
K6_PAIR_N_RATIO = 0.9            # median candidate n / reference n (valid samples)
K6_WAKELAT_GROUP_GAPS = 300      # median of a tier's per-row waker gaps (rows today 35-280 of 1500, pre-fix path 700-1150); single rows are noise (vCPU steal, thread placement: 987 seen)


def row_wakelat(row):
    """(p50 us, waker gaps) of the wakelat_prof measurement a K6 row recorded, or None.  Rows without a `summary` (plan-only dicts) have none; a real row's record is
    summary.probes.records[*].measurement."""
    summary = row.get('summary')
    if not isinstance(summary, dict) or not isinstance(summary.get('probes'), dict):
        return None
    for record in summary['probes'].get('records') or []:
        measurement = record.get('measurement') if isinstance(record, dict) else None
        if (isinstance(measurement, dict) and measurement.get('probe') == 'wakelat_prof' and type(measurement.get('p50_us')) is int
                and type(measurement.get('waker_gaps')) is int):
            return measurement['p50_us'], measurement['waker_gaps']
    return None


def row_wakelat_cross(row):
    """(waker gaps, valid samples n) of the CROSS-CPU phase of a row's wakelat_prof measurement (fixtures/wakelat_prof.c: waker CPU 0, waiter CPU 1, best effort pins; every current record has it), or
    None for an older record shape.  This is the paired gaps-ratio basis: a blob with real affinity (pinned: x_pinned 1) and one whose guest has a single Linux CPU and refuses the pin (the reference
    before fbe2bcdb: x_pinned 0, threads left to the host scheduler) place the two threads identically only when they are on different host CPUs.  A candidate x_n below
    k6_probes.K6_WAKELAT_MIN_N cannot occur in a passing row (run_k6_fixture bounds it per row)."""
    summary = row.get('summary')
    if not isinstance(summary, dict) or not isinstance(summary.get('probes'), dict):
        return None
    for record in summary['probes'].get('records') or []:
        measurement = record.get('measurement') if isinstance(record, dict) else None
        if (isinstance(measurement, dict) and measurement.get('probe') == 'wakelat_prof'
                and type(measurement.get('x_waker_gaps')) is int and type(measurement.get('x_n')) is int):
            return measurement['x_waker_gaps'], measurement['x_n']
    return None


def row_wakelat_n(row):
    """The valid-sample count n of the wakelat_prof measurement a K6 row recorded, or None (same lookup as row_wakelat)."""
    summary = row.get('summary')
    if not isinstance(summary, dict) or not isinstance(summary.get('probes'), dict):
        return None
    for record in summary['probes'].get('records') or []:
        measurement = record.get('measurement') if isinstance(record, dict) else None
        if isinstance(measurement, dict) and measurement.get('probe') == 'wakelat_prof' and type(measurement.get('n')) is int:
            return measurement['n']
    return None


def _median(values):
    mid = len(values) // 2
    return values[mid] if len(values) % 2 else (values[mid - 1] + values[mid]) / 2


def wakelat_group_gate(group):
    """(ok, p50 median, p50 samples, gaps median, gaps samples): a group of real rows (rows carrying a summary) needs a measurement from every row, the MEDIAN p50 <=
    K6_WAKELAT_GROUP_P50_US and the MEDIAN waker gaps <= K6_WAKELAT_GROUP_GAPS.  A group with no summaries at all (plan-level tests) has nothing to judge."""
    if not any(isinstance(row.get('summary'), dict) for row in group):
        return True, None, [], None, []
    found = [row_wakelat(row) for row in group]
    p50s = sorted(f[0] for f in found if f is not None)
    gaps = sorted(f[1] for f in found if f is not None)
    if len(p50s) != len(group):
        return False, None, p50s, None, gaps
    p50, gap = _median(p50s), _median(gaps)
    return p50 <= K6_WAKELAT_GROUP_P50_US and gap <= K6_WAKELAT_GROUP_GAPS, p50, p50s, gap, gaps


def wakelat_n_gate(group):
    """(ok, n median, n samples): the MEDIAN valid-sample count of a tier's rows >= K6_WAKELAT_GROUP_MIN_N.  Rows without any n (plan-level dicts, or measurements that never carried one) have
    nothing to judge; once any row carries n every row must."""
    found = [row_wakelat_n(row) for row in group]
    samples = sorted(n for n in found if n is not None)
    if not samples:
        return True, None, []
    if len(samples) != len(group):
        return False, None, samples
    median = _median(samples)
    return median >= K6_WAKELAT_GROUP_MIN_N, median, samples


def row_load(row):
    """The kvmhost 1-minute load a K6 row ran under (mean of the start and end samples the matrix recorded in row['host_load']) and its CPU count, or (None, None).  Rows without the
    record (plan-level dicts, older results) are treated as measurable by the absolute gates."""
    samples, cpus = [], None
    for key in ('start', 'end'):
        try:
            host = row['host_load'][key]['kvmhost']
            samples.append(float(host['loadavg'][0]))
            cpus = host.get('cpus') or cpus
        except (KeyError, IndexError, TypeError, ValueError):
            continue
    return (sum(samples) / len(samples), cpus) if samples else (None, None)


def row_measurable(row):
    """The absolute wake-latency numbers mean something only while the VM host is not oversubscribed: load <= the host's CPU count (K6_MEASURABLE_LOAD when the sample has no count).
    Matrix #5 measured the knee at the 14 cores: 11.0 median waker gaps 104-125 up to load 13, 303-642 above it (n 1378 down to 1070), with no code change."""
    load, cpus = row_load(row)
    return load is None or load <= (cpus or K6_MEASURABLE_LOAD)


def _ratio_median(values):
    return _median(sorted(values)) if values else None


def wakelat_pair_gate(candidates, controls):
    """Paired control: candidate row n against control row n of the same tier (same driver and fixture, REFERENCE production blob, run minutes apart under the same host load).
    Per pair: gaps ratio (cand + 10) / (ref + 10) (the +10 keeps tiny counts from dominating), p50 ratio, n ratio; the gate is the MEDIAN of each over the tier:
    gaps <= K6_PAIR_GAPS_RATIO, p50 <= K6_PAIR_P50_RATIO, n >= K6_PAIR_N_RATIO.  Returns (ok, detail); every candidate needs its control's measurement or the pair cannot judge."""
    by_repeat = {row.get('repeat'): row for row in controls}
    pairs = []
    bases = set()
    for row in candidates:
        control = by_repeat.get(row.get('repeat'))
        mine = (row_wakelat(row), row_wakelat_n(row))
        theirs = (row_wakelat(control), row_wakelat_n(control)) if control is not None else (None, None)
        if control is None or None in mine or None in theirs:
            return False, dict(pairs=len(pairs), complete=False)
        (p50, gaps), n = mine
        (rp50, rgaps), rn = theirs
        cross, rcross = row_wakelat_cross(row), row_wakelat_cross(control)
        if cross is not None and rcross is not None:
            basis, gaps_ratio = 'cross-cpu', (cross[0] + 10) / (rcross[0] + 10)        # like with like: both blobs place waker and waiter on different CPUs
        elif cross is None and rcross is None:
            basis, gaps_ratio = 'same-cpu', (gaps + 10) / (rgaps + 10)                  # no cross-CPU phase on either (older record shape / one-CPU guest)
        else:
            return False, dict(pairs=len(pairs), complete=False)                       # exactly one side measured the cross-CPU phase: not comparable
        bases.add(basis)
        pairs.append(dict(repeat=row.get('repeat'), gaps_ratio=gaps_ratio, gaps_basis=basis, same_cpu_gaps_ratio=(gaps + 10) / (rgaps + 10),
                          p50_ratio=p50 / rp50 if rp50 else None,
                          n_ratio=n / rn if rn else None, load=row_load(row)[0], control_load=row_load(control)[0]))
    if not pairs or any(p['p50_ratio'] is None or p['n_ratio'] is None for p in pairs) or len(bases) > 1:       # a tier mixing cross-CPU and same-CPU pairs cannot be judged by one median
        return False, dict(pairs=len(pairs), complete=False)
    gaps_median = _ratio_median([p['gaps_ratio'] for p in pairs])
    p50_median = _ratio_median([p['p50_ratio'] for p in pairs])
    n_median = _ratio_median([p['n_ratio'] for p in pairs])
    catastrophic = [row['id'] for row in candidates if row_wakelat(row)[0] > K6_ROW_P50_LIMIT_US * K6_CATASTROPHIC_FACTOR]      # equally bad under load is not parity
    ok = gaps_median <= K6_PAIR_GAPS_RATIO and p50_median <= K6_PAIR_P50_RATIO and n_median >= K6_PAIR_N_RATIO and not catastrophic
    return ok, dict(pairs=len(pairs), complete=True, gaps_ratio_median=gaps_median, gaps_ratio_limit=K6_PAIR_GAPS_RATIO,
                    gaps_basis=sorted(bases), cross_gaps_median=dict(cand=_median(sorted(row_wakelat_cross(r)[0] for r in candidates)), ref=_median(sorted(row_wakelat_cross(by_repeat[r.get('repeat')])[0] for r in candidates))) if bases == {'cross-cpu'} else None, same_cpu_gaps_ratio_median=_ratio_median([p['same_cpu_gaps_ratio'] for p in pairs]),   # the same-CPU ratio is KPI only: not gated
                    p50_ratio_median=p50_median, p50_ratio_limit=K6_PAIR_P50_RATIO, n_ratio_median=n_median, n_ratio_floor=K6_PAIR_N_RATIO,
                    ratios=pairs)


K6_ROW_P50_LIMIT_US = 40          # the driver's per-row wakelat_prof p50 limit (k6_probes ('wakelat_prof', ... '40' ...))
K6_CATASTROPHIC_FACTOR = 25      # a control (or candidate) p50 above 25x that limit (1 ms) is stalled, not slow: invalid as a baseline / fails the pair
K6_CONTROL_MAX_P90_OVER_P50 = 8  # a control whose p90 is > 8x its p50 is bimodal/starved: its ratio would be meaningless
K6_PAIR_LOAD_RATIO = 3.0         # candidate and control ran back to back: host load more than 3x apart makes the ratio a load measurement, not a blob difference
K6_CONTROL_MIN_N = 300           # a control's wakelat_prof must have this many valid samples (k6_probes.K6_WAKELAT_MIN_N) to be a measurement at all


def control_valid(row):
    """A control row is the LOAD BASELINE: it is judged on validity only, never on the absolute latency limits.  Valid = the row completed and measured: no timeout, panic, DEAD, stall abort or
    budget overrun, exactly one summary, the driver's commands and evidence passed, the probes ran, every probe other than wakelat_prof passed, and wakelat_prof produced a measurement with
    at least K6_CONTROL_MIN_N valid samples, a p50 below K6_CATASTROPHIC_FACTOR x the per-row limit (1 ms: a stalled reference makes any candidate pass the ratio gates) and a sane distribution
    (p90 <= K6_CONTROL_MAX_P90_OVER_P50 x p50).  Pairs whose host load differs by more than K6_PAIR_LOAD_RATIO are uncontrolled (see k6_group_results).  A slow reference (p50 116 us at kvmhost load 16: matrix #8 k6-11-c2 failed the driver's per-row 40 us limit) is exactly the baseline a candidate
    under the same load must be compared with; discarding it threw the measurement away and fell back to the absolute limits the pairing exists to replace."""
    summary = row.get('summary')
    if not isinstance(summary, dict) or not isinstance(summary.get('probes'), dict):
        return False
    if (row.get('timed_out') or row.get('panic_detected') or row.get('dead_detected') or row.get('summary_count') != 1
            or summary.get('dead_detected') or summary.get('stall_abort') or summary.get('budget_exceeded')):
        return False
    if summary.get('commands_passed') is not True or summary.get('evidence_passed') is not True or summary.get('probes_run') is not True:
        return False
    records = summary['probes'].get('records') or []
    if any(isinstance(record, dict) and record.get('probe') != 'wakelat_prof' and record.get('passed') is not True for record in records):
        return False
    n = row_wakelat_n(row)
    wake = row_wakelat(row)
    if wake is None or n is None or n < K6_CONTROL_MIN_N or wake[0] > K6_ROW_P50_LIMIT_US * K6_CATASTROPHIC_FACTOR:
        return False
    cross = row_wakelat_cross(row)
    if cross is not None and cross[1] < K6_CONTROL_MIN_N:                                  # the cross-CPU phase is the gaps baseline: it must have measured too
        return False
    for record in records:                                      # internally sane distribution: not bimodal / starved
        measurement = record.get('measurement') if isinstance(record, dict) else None
        if isinstance(measurement, dict) and measurement.get('probe') == 'wakelat_prof':
            p90 = measurement.get('p90_us')
            if type(p90) is int and wake[0] > 0 and p90 > K6_CONTROL_MAX_P90_OVER_P50 * wake[0]:
                return False
    return True


def control_usable(row):
    """A control row that measured the reference: qualified (no DEAD, one summary), or valid by control_valid() even when the driver failed it on a latency limit."""
    return bool(row['qualified'] and not row.get('dead_detected') and row.get('summary_count') == 1) or control_valid(row)


def candidates_passed(components):
    """The run's selected_passed over its CANDIDATE rows: a control row only measures the reference blob (its validity is judged by control_usable inside k6_group_results; an invalid control
    makes its pair uncontrolled and the group fails only on a candidate failure), so a control row's own `qualified` never fails the run."""
    return all(row['qualified'] for row in components if not row.get('control'))


def k6_group_results(rows, runs_11=5, runs_110=0):
    """Per tier: the candidate rows (and, with a reference pair, the interleaved control rows) and the wake-latency verdict.
    Without controls: the absolute medians (p50 <= 22 us, gaps <= 300, n >= 1000) over the MEASURABLE rows (host load <= its CPU count); fewer than half the required rows measurable cannot be
    judged and fails closed (wakelat_unmeasurable).  With controls: the paired ratio gate (wakelat_pair_gate) decides for the pairs whose control measured cleanly, and the absolute medians over the measurable rows must still hold
    when at least K6_ABSOLUTE_MIN_ROWS rows are measurable (informational below that); a control is judged on validity only (control_valid: completed + measured, never the absolute latency limits; a slow valid control is the baseline under load and is reported in control_slow_valid); a pair whose control is INVALID is 'uncontrolled' (reported in control_failures) and its candidate is judged by the
    absolute limits instead; the group fails only on a candidate failure.  The load every row ran under is recorded."""
    groups = {}
    for tier, required in k6_tier_requirements(runs_11, runs_110).items():
        everyone = [row for row in rows if row['component'] == 'k6' and row['tier'] == tier]
        group = [row for row in everyone if not row.get('control')]
        controls = [row for row in everyone if row.get('control')]
        measurable = [row for row in group if row_measurable(row)]
        loads = [row_load(row)[0] for row in group if row_load(row)[0] is not None]
        wake_ok, median, samples, gap_median, gap_samples = wakelat_group_gate(measurable) if measurable else (True, None, [], None, [])
        n_ok, n_median, n_samples = wakelat_n_gate(measurable) if measurable else (True, None, [])
        absolute_ok = wake_ok and n_ok
        unmeasurable = False
        pair_ok, pair, evidence = None, None, None
        # A control row is only a measurement of the REFERENCE under the same host load.  When the reference itself fails a row (an old blob's own fault) the pair is 'uncontrolled': the
        # candidate row is then judged by the absolute limits (measurable-load rule) and the control failure is reported; the group fails only if a CANDIDATE fails.
        candidates_by_repeat = {row.get('repeat'): row for row in group}

        def same_window(control):
            """candidate and control ran back to back: their host loads within K6_PAIR_LOAD_RATIO of each other (unknown loads cannot disagree)"""
            candidate = candidates_by_repeat.get(control.get('repeat'))
            a, b = (row_load(candidate)[0] if candidate else None), row_load(control)[0]
            return a is None or b is None or min(a, b) <= 0 or max(a, b) / min(a, b) <= K6_PAIR_LOAD_RATIO
        usable = {row.get('repeat'): row for row in controls
                  if control_usable(row) and row_wakelat(row) is not None and row_wakelat_n(row) is not None and same_window(row)}
        controlled = [row for row in group if row.get('repeat') in usable]
        uncontrolled = [row for row in group if row.get('repeat') not in usable]
        control_failures = sorted(row['id'] for row in controls if not control_usable(row))
        control_off_window = sorted(row['id'] for row in controls if control_usable(row) and row_wakelat(row) is not None and not same_window(row))      # valid, but ran at a load > K6_PAIR_LOAD_RATIO x its candidate's
        control_slow_valid = sorted(row['id'] for row in controls if not row['qualified'] and row.get('repeat') in usable)      # failed the driver's latency limit, valid as a baseline
        if controls and controlled:
            pair_ok, pair = wakelat_pair_gate(controlled, list(usable.values()))
            absolute_applies = len(measurable) >= K6_ABSOLUTE_MIN_ROWS
            verdict = pair_ok and (absolute_ok or not absolute_applies)
            un_measurable = [row for row in uncontrolled if row_measurable(row)]
            if un_measurable:
                verdict = verdict and wakelat_group_gate(un_measurable)[0] and wakelat_n_gate(un_measurable)[0]
            # evidence floor (the no-controls branch fails closed for the same reason): a tier judged by one pair plus rows nobody could measure proves nothing
            evidence = len(controlled) + len(un_measurable)
            verdict = verdict and evidence >= (required + 1) // 2
        else:
            absolute_applies = True
            unmeasurable = bool(loads) and len(measurable) < (required + 1) // 2
            verdict = absolute_ok and not unmeasurable
        groups[tier] = dict(required_runs=required, rows=[row['id'] for row in group],
                            control_rows=[row['id'] for row in controls], control_failures=control_failures, control_off_window=control_off_window, control_slow_valid=control_slow_valid, uncontrolled_rows=[row['id'] for row in uncontrolled] if controls else [], wakelat_evidence_rows=evidence,
                            wakelat_p50_median_us=median, wakelat_p50_group_limit_us=K6_WAKELAT_GROUP_P50_US, wakelat_p50_samples=samples,
                            wakelat_gaps_median=gap_median, wakelat_gaps_group_limit=K6_WAKELAT_GROUP_GAPS, wakelat_gaps_samples=gap_samples,
                            wakelat_n_median=n_median, wakelat_n_group_min=K6_WAKELAT_GROUP_MIN_N, wakelat_n_samples=n_samples, wakelat_n_ok=n_ok,
                            wakelat_group_ok=verdict,
                            wakelat_absolute_ok=absolute_ok, wakelat_absolute_applies=absolute_applies,
                            wakelat_measurable_rows=len(measurable), wakelat_unmeasurable=unmeasurable,
                            host_load_median=_median(sorted(loads)) if loads else None, host_load_max=max(loads) if loads else None,
                            wakelat_pair_ok=pair_ok, wakelat_pair=pair,
                            qualified=len(group) == required and (not controls or len(controls) == required) and verdict and all(
                                row['qualified'] and not row.get('dead_detected') and row.get('summary_count') == 1 for row in group))
    return groups


def run(args, repo, *, backend=None):
    if not args.driver_sha or args.blob_pair is None or not args.pair_name or not args.slots:
        raise ValueError('--backend core requires --driver-sha, --blob-pair, --pair-name and explicitly assigned --slots')
    if args.host != 'kvmhost':
        raise ValueError('the core VM backend runs only on kvmhost')
    slots = [int(slot) for slot in args.slots]
    if len(set(slots)) != len(slots) or not slots or any(slot not in range(1, 7) for slot in slots):
        raise ValueError('--slots must be distinct numbers 1 through 6')
    deferred = {int(slot) for slot in getattr(args, 'defer_slots', [])}
    if not deferred.issubset(slots):
        raise ValueError('--defer-slots must be a subset of the assigned --slots')
    if args.component_timeout < 1 or (args.execute and args.dry_run):
        raise ValueError('positive --component-timeout and at most one of --execute/--dry-run are required')
    if any(character not in 'abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_.-' for character in args.pair_name):
        raise ValueError('--pair-name must contain only letters, digits, dot, underscore or dash')
    commit = resolve_commit(repo, args.driver_sha)
    stamp = datetime.now(timezone.utc).strftime('%Y%m%dT%H%M%S%fZ')
    output = (args.output or repo / 'artifacts/nightly-core' / stamp / 'matrix.json').resolve()
    output.parent.mkdir(parents=True, exist_ok=True)
    directory = Path(tempfile.mkdtemp(prefix=output.stem + '-run-', dir=output.parent))
    shared = directory / 'source-cache' / commit
    if args.include_k6 and getattr(args, 'k6_runs_11', 5) < 1:
        raise ValueError('--k6-runs-11 must be positive')
    tiers = tuple(getattr(args, 'tiers', DEFAULT_TIERS))
    runs_110 = getattr(args, 'k6_runs_110', 0)
    if getattr(args, 'k6_reference_pair', None) is not None and not args.include_k6:
        raise ValueError('--k6-reference-pair needs --include-k6')
    if getattr(args, 'k6_reference_source', None) and getattr(args, 'k6_reference_pair', None) is None:
        raise ValueError('--k6-reference-source needs --k6-reference-pair')
    rows = component_plan(args.components, slots, args.include_k6, getattr(args, 'k6_runs_11', 5),
                          getattr(args, 'include_production', False), tiers, runs_110,
                          k6_controls=getattr(args, 'k6_reference_pair', None) is not None)
    subset = getattr(args, 'rows', None)
    if subset:
        rows = select_rows(rows, subset, slots)
    for row in rows:
        row.update(source_commit=commit, driver_commit=commit)
        if getattr(args, 'k6_reference_source', None) and row['variant'] == 'core-ref':
            row['source_tree'] = REFERENCE_SOURCE_TREE
    record = {'schema': 1, 'kind': 'core_nightly_matrix', 'run_id': stamp, 'driver_commit': commit,
              'pair_name': args.pair_name, 'slots': slots, 'dry_run': not args.execute,
              'simulation': bool(backend is not None and backend.simulation),
              'shared_source_cache': str(shared), 'source_extractions': 0,
              'tiers': list(tiers), 'k6_runs_110': runs_110, 'row_subset': sorted(subset) if subset else None,
              'includes_k6': any(row['component'] == 'k6' for row in rows),
              'components': [{**row, 'exit_status': None, 'timed_out': False, 'qualified': False,
                              'ledger': str(directory / row['id'] / 'driver.jsonl'), 'status': 'planned',
                              'command': driver_command(row, directory / row['id'] / 'source',
                                                        directory / row['id'] / 'driver.jsonl', stamp + '-' + row['id'])}
                             for row in rows],
              'qualified': False, 'output': str(output), 'artifacts': str(directory)}
    record.update(matrix_pid=os.getpid(), deferred_slots=sorted(deferred), deferred_slots_admitted=not deferred)
    record.update(includes_production=getattr(args, 'include_production', False),
                  k6_driver_flags=list(K6_DRIVER_FLAGS), k6_run_cap_seconds=K6_RUN_BUDGET_SECONDS,
                  k6_stall_timeout_seconds=K6_STALL_TIMEOUT_SECONDS, k6_init_timeout_seconds=K6_INIT_TIMEOUT_SECONDS)
    try:
        pair = directory / 'pair'
        record['blob_pair'] = freeze_pair(args.blob_pair.resolve(), pair, args.pair_name)
        reference = getattr(args, 'k6_reference_pair', None)
        if reference is not None:
            record['k6_reference'] = freeze_reference(reference.resolve(), pair, getattr(args, 'k6_reference_name', None) or reference.name,
                                                      repo, getattr(args, 'k6_reference_source', None))
        for collection in (rows, record['components']):
            for row in collection:
                row['blob_sha256'] = (record['k6_reference'] if row['variant'] == 'core-ref' else record['blob_pair']['variants'][row['variant']])['blob_sha256']
        drivers, archive_sha = freeze_source(repo, commit, shared)
        record.update(source_archive_sha256=archive_sha, source_extractions=1,
                      drivers={name: hashlib.sha256(data).hexdigest() for name, data in drivers.items()})
        reused = {}
        resume = getattr(args, 'resume_record', None)
        if resume is not None:
            reused = collect_completed(resume, commit, drivers,
                                       {name: item['blob_sha256'] for name, item in record['blob_pair']['variants'].items()})
            for row in rows:
                if row['id'] in reused and row['variant'] != reused[row['id']]['variant']:
                    raise ValueError('resume blob variant differs from planned row: ' + row['id'])
            record['components'] = [dict(reused[row['id']], blob_sha256=row['blob_sha256'],
                                         status=reused[row['id']].get('status', 'completed'))
                                    if row['id'] in reused else row for row in record['components']]
            record['resume_record'] = str(resume.resolve())
            record['reused_components'] = sorted(set(reused) & {row['id'] for row in rows})
        if args.execute:
            environment = dict(os.environ)
            if backend is None:
                environment['KVM_KMOD_KEY'] = str(resolve_ssh_key(repo))
            backend = backend or NativeBackend(args, environment)
            with ExitStack() as locks:
                def lock_slot(slot):
                    lock_root = directory if backend.simulation else Path(tempfile.gettempdir())
                    lock_path = lock_root / f'klkl-matrix-{os.getuid()}-{hashlib.sha256(args.host.encode()).hexdigest()[:12]}-slot{slot}.lock'
                    lock = locks.enter_context(lock_path.open('a'))
                    fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
                for slot in sorted(slots):
                    lock_slot(slot)
                admission = threading.Event()
                if deferred:
                    def admit_deferred(signum, frame):
                        record['deferred_slots_admitted'] = True
                        record['deferred_slots_admitted_at'] = datetime.now(timezone.utc).isoformat()
                        admission.set()
                    previous = signal.signal(signal.SIGUSR1, admit_deferred)
                    locks.callback(signal.signal, signal.SIGUSR1, previous)
                else:
                    admission.set()
                k6_admission = threading.Event()
                extra_admission = threading.Event()
                extra_admission.set()
                extra_slots_path = getattr(args, 'k6_extra_slots_file', None)
                admitted_extra = set()
                def extra_slots():
                    if extra_slots_path is not None and extra_admission.is_set():
                        extra_admission.clear()
                        grant = json.loads(extra_slots_path.read_text())
                        requested = grant['slots']
                        if not isinstance(requested, list) or any(type(slot) is not int or slot not in (5, 6) for slot in requested):
                            raise ValueError('extra K6 grants may contain only explicitly handed-off slots 5 and 6')
                        for slot in requested:
                            if slot not in slots and slot not in admitted_extra:
                                lock_slot(slot)
                                admitted_extra.add(slot)
                        record['extra_slots_admitted'] = sorted(admitted_extra)
                        record['extra_slots_receipt'] = str(extra_slots_path.resolve())
                        save(output, record)
                    return sorted(admitted_extra)
                k6_receipt_path = getattr(args, 'k6_driver_sha_file', None)
                if k6_receipt_path is not None and any(row['component'] == 'k6' for row in rows):
                    def admit_k6(signum, frame):
                        k6_admission.set()
                        extra_admission.set()
                    previous_k6 = signal.signal(signal.SIGUSR2, admit_k6)
                    locks.callback(signal.signal, signal.SIGUSR2, previous_k6)
                    record['k6_driver_pending'] = True
                    record['k6_driver_receipt'] = str(k6_receipt_path.resolve())
                    if k6_receipt_path.exists() and json.loads(k6_receipt_path.read_text()).get('driver_ready') is True:
                        k6_admission.set()
                else:
                    k6_admission.set()
                save(output, record)
                for phase in range(4):
                    phase_drivers = drivers
                    if phase == 3 and k6_receipt_path is not None and any(row['component'] == 'k6' for row in rows):
                        k6_admission.wait()
                        receipt = json.loads(k6_receipt_path.read_text())
                        if receipt['base_source_commit'] != commit:
                            raise ValueError('K6 driver receipt belongs to a different base source')
                        if (receipt.get('run_cap_seconds') != K6_RUN_BUDGET_SECONDS
                                or receipt.get('stall_abort_seconds') != K6_STALL_TIMEOUT_SECONDS
                                or receipt.get('init_timeout_seconds') != K6_INIT_TIMEOUT_SECONDS):
                            raise ValueError('K6 receipt must enforce the recorded 900/120/300 policy')
                        followup = resolve_commit(repo, receipt['driver_commit'])
                        content = git(repo, 'show', followup + ':scripts/core-k6.py')
                        content_sha = hashlib.sha256(content).hexdigest()
                        if receipt['driver_sha256'] != content_sha:
                            raise ValueError('K6 follow-up driver checksum mismatch')
                        bank = directory / 'driver-overrides'
                        bank.mkdir()
                        path = bank / 'core-k6.py'
                        path.write_bytes(content)
                        path.chmod(0o444)
                        phase_drivers = dict(drivers)
                        phase_drivers['scripts/core-k6.py'] = content
                        for row in rows:
                            if row['component'] == 'k6':
                                row.update(driver_commit=followup, wall_timeout_seconds=K6_RUN_BUDGET_SECONDS)
                        record['k6_driver_pending'] = False
                        record['k6_followup_driver'] = dict(receipt, driver_commit=followup, driver_path=str(path))
                        save(output, record)
                    groups = {slot: [row for row in rows if row['phase'] == phase and row['slot'] == slot
                                     and row['id'] not in reused] for slot in slots}
                    def worker(group):
                        results = []
                        for row in group:
                            if row['slot'] in deferred:
                                admission.wait()
                            if row['component'] in ('k5-network-package', 'k6'):
                                suffix = '-production' if record['includes_production'] and row['variant'] == 'core' else ''
                                required = [name + suffix + '-' + row['tier'] for name in ('k2', 'k3', 'k4')]
                                qualified = {item['id']: item['qualified'] for item in record['components']}
                                missing = [name for name in required if not qualified.get(name)]
                                if missing:
                                    blocked = {**row, 'status': 'blocked', 'exit_status': None, 'timed_out': False,
                                               'qualified': False, 'blocked_on': missing,
                                               'ledger': str(directory / row['id'] / 'driver.jsonl')}
                                    Path(blocked['ledger']).parent.mkdir()
                                    Path(blocked['ledger']).write_text(json.dumps(blocked) + '\n')
                                    results.append(blocked)
                                    continue
                            results.append(execute_component(row, directory=directory / row['id'], shared_source=shared,
                                                             drivers=phase_drivers, pair=pair, backend=backend, run_id=stamp))
                        return results
                    def retain_result(result):
                        index = next(index for index, row in enumerate(record['components']) if row['id'] == result['id'])
                        record['components'][index] = dict(result, status=result.get('status', 'completed'))
                        save(output, record)
                    if phase == 3:
                        phase_rows = [row for row in rows if row['phase'] == 3]
                        record['k6_parallel'] = dispatch_k6(phase_rows, slots, lambda row: worker([row])[0],
                                                            retain_result, extra_slots if extra_slots_path is not None else None)
                        save(output, record)
                    else:
                        with concurrent.futures.ThreadPoolExecutor(max_workers=len(slots)) as pool:
                            futures = [pool.submit(worker, group) for group in groups.values() if group]
                            for future in concurrent.futures.as_completed(futures):
                                for result in future.result():
                                    retain_result(result)
            record['selected_passed'] = candidates_passed(record['components'])
            record['warnings'] = {'rows': [row['id'] for row in record['components'] if row.get('warnings')],
                                  'count': sum(len(row.get('warnings') or []) for row in record['components'])}
            record['qualified'] = record['selected_passed'] and not record['simulation']
            if record['includes_k6']:
                record['k6_groups'] = k6_group_results(record['components'], getattr(args, 'k6_runs_11', 5), runs_110)
                record['selected_passed'] = record['selected_passed'] and all(
                    group['qualified'] for group in record['k6_groups'].values())
                record['qualified'] = record['selected_passed'] and not record['simulation']
        # Complete formal scope = every K0-K5 gate on every tier against both sealed blobs.  K6 is not part of it by default (on demand: --include-k6 for commits touching futex/scheduler/vcpu/
        # lease code); when K6 IS included it must carry its full required row counts (30 on 11.4, 30 on 11.0 when that tier is planned) or the scope is not complete.
        smoke_scope = not subset and list(args.components) == ['smoke'] and set(tiers) == set(ALL_TIERS) and len(tiers) == len(ALL_TIERS)
        record['k7_complete_scope'] = smoke_scope or (not subset and set(args.components) - {'k6'} == set(BASE_COMPONENTS) and record['includes_production']
                                       and (not record['includes_k6'] or (getattr(args, 'k6_runs_11', 5) >= 30 and ('11.0' not in tiers or runs_110 >= 30))))
    except (OSError, ValueError, KeyError, RuntimeError, subprocess.SubprocessError, tarfile.TarError) as error:
        record['error'] = str(error)
        record['qualified'] = False
        record['selected_passed'] = False
    finally:
        try:
            remove_source_tree(shared.parent)
            record['source_cache_removed'] = True
        except OSError as error:
            record['source_cache_cleanup_error'] = str(error)
            record['selected_passed'] = record['qualified'] = False
    record['finished_at'] = datetime.now(timezone.utc).isoformat()
    record['results_by_blob_sha256'] = {}
    for variant, identity in record.get('blob_pair', {}).get('variants', {}).items():
        group = [row for row in record['components'] if row['variant'] == variant]
        record['results_by_blob_sha256'][identity['blob_sha256']] = dict(
            variant=variant, rows=[row['id'] for row in group],
            passed=sum(row['qualified'] for row in group),
            failed=sum(not row['qualified'] and row.get('status') == 'completed' for row in group),
            blocked=sum(row.get('status') == 'blocked' for row in group),
            not_executed=sum(row.get('status') == 'planned' for row in group),
            qualified=bool(group) and all(row['qualified'] for row in group))
    save(output, record)
    print(json.dumps(record), flush=True)
    return 0 if (not args.execute and 'error' not in record and 'source_cache_cleanup_error' not in record) or record.get('selected_passed') else 1


def main(argv=None, repo=None):
    """The controller entry point: any subset of rows, planned or executed.  Not the nightly (scripts/run-nightly-matrix.py runs the full scope)."""
    import argparse
    parser = argparse.ArgumentParser(description=main.__doc__)
    add_arguments(parser)
    parser.set_defaults(backend='core')
    parser.add_argument('--host', default='kvmhost')
    args = parser.parse_args(argv)
    for name in ('driver_sha', 'blob_pair', 'pair_name', 'slots'):
        if getattr(args, name) is None:
            parser.error('--' + name.replace('_', '-') + ' is required')
    if args.backend != 'core':
        parser.error('--backend core is the only backend')
    return run(args, repo or Path(__file__).resolve().parents[2])


if __name__ == '__main__':
    sys.exit(main())
