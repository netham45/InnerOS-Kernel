"""Read-only recovery of terminal baseline evidence from an interrupted matrix.

Only the aggregate and immediate component result files are read. In particular,
source views, the shared source cache, ledgers and banked blobs are never opened.
K6 evidence is deliberately outside this collector's scope.
"""

import hashlib
import json
from pathlib import Path


_VARIANTS = {
    'k0': 'core-test', 'k0-pagecache': 'core', 'k1': 'core-test', 'k1-production': 'core',
    'k2': 'core-test', 'k3': 'core-test', 'k4': 'core-test',
    'k5-tty-pty': 'core-test', 'k5-socket': 'core-test',
    'k5-rfb': 'core-test', 'k5-network-package': 'core',
}
_TIERS = ('11', '14', '14m')
_BASELINE_DRIVERS = {f'scripts/core-k{number}.py' for number in range(6)}
_UNFINISHED = ('planned', 'pending', 'running')


def _read_record(path):
    try:
        record = json.loads(path.read_text())
    except (OSError, UnicodeError, ValueError) as error:
        raise ValueError(f'{path}: cannot read matrix evidence: {error}') from error
    if not isinstance(record, dict):
        raise ValueError(f'{path}: expected a record object')
    return record


def _identity(row, path):
    component, tier = row.get('component'), row.get('tier')
    if component == 'k6':
        return None
    if not isinstance(component, str) or component not in _VARIANTS:
        raise ValueError(f'{path}: invalid baseline component identity')
    production = row.get('production', False)
    qualification = row.get('blob_qualification')
    if (type(production) is not bool or qualification not in (None, 'test', 'production')
            or (production and component in ('k1', 'k1-production'))):
        raise ValueError(f'{path}: invalid baseline blob qualification')
    expected_variant = _VARIANTS[component]
    if component == 'k5-network-package' and qualification == 'test':
        expected_variant = 'core-test'
    if production:
        expected_variant = 'core'
    if qualification is not None and qualification != ('production' if expected_variant == 'core' else 'test'):
        raise ValueError(f'{path}: baseline blob qualification contradicts variant')
    if (tier not in _TIERS
            or (tier == '14m' and component not in ('k0', 'k1', 'k1-production'))
            or row.get('variant') != expected_variant
            or row.get('id') != component + ('-production' if production else '') + '-' + tier):
        raise ValueError(f'{path}: invalid baseline component identity')
    return row['id']


def _check_drivers(recorded, expected, relevant, path):
    if relevant not in expected:
        raise ValueError(f'{path}: expected bytes missing for {relevant}')
    if not isinstance(recorded, dict):
        raise ValueError(f'{path}: missing driver_sha256 mapping')
    # K6 may have a separately admitted driver revision. It cannot invalidate
    # baseline evidence; all supplied baseline driver inputs must still match.
    for name, sha in expected.items():
        if recorded.get(name) != sha:
            raise ValueError(f'{path}: driver checksum mismatch for {name}')


def collect_completed(record_path, source_commit, driver_bytes, blob_sha_by_variant):
    """Return original terminal baseline rows plus ``reused_from`` provenance.

    A per-component result takes precedence over its aggregate copy, which may
    still be planned after an interrupt. Explicit blocked aggregate records use
    the aggregate's driver map because older controllers did not copy it into
    those rows. Active or not-yet-cleaned source views are never reusable.
    Invalid evidence raises ValueError rather than becoming a fresh execution.
    Relative artifact paths are interpreted relative to the aggregate file.
    """
    record_path = Path(record_path).absolute()
    aggregate = _read_record(record_path)
    if not isinstance(source_commit, str) or not source_commit:
        raise ValueError('expected source_commit must be nonempty')
    if not isinstance(driver_bytes, dict) or any(not isinstance(data, bytes) for data in driver_bytes.values()):
        raise ValueError('expected driver inputs must map paths to bytes')
    expected_drivers = {name: hashlib.sha256(data).hexdigest()
                        for name, data in driver_bytes.items() if name in _BASELINE_DRIVERS}
    if not isinstance(blob_sha_by_variant, dict) or set(blob_sha_by_variant) != {'core', 'core-test'}:
        raise ValueError('expected sealed blob pair must contain core and core-test')
    pair = aggregate.get('blob_pair')
    variants = pair.get('variants') if isinstance(pair, dict) else None
    if not isinstance(variants, dict) or set(variants) != set(blob_sha_by_variant):
        raise ValueError(f'{record_path}: missing or invalid sealed blob pair')
    for variant, sha in blob_sha_by_variant.items():
        if (not isinstance(sha, str) or not sha or not isinstance(variants[variant], dict)
                or variants[variant].get('blob_sha256') != sha):
            raise ValueError(f'{record_path}: sealed blob checksum mismatch for {variant}')
    artifacts_value = aggregate.get('artifacts')
    if not isinstance(artifacts_value, str) or not artifacts_value:
        raise ValueError(f'{record_path}: missing artifacts directory')
    artifacts = Path(artifacts_value)
    if not artifacts.is_absolute():
        artifacts = record_path.parent / artifacts
    if not artifacts.is_dir() or artifacts.is_symlink():
        raise ValueError(f'{record_path}: artifacts must be a real directory')
    rows = aggregate.get('components')
    if not isinstance(rows, list):
        raise ValueError(f'{record_path}: missing component records')
    completed = {}
    seen = set()

    def retain(row, path, *, result_file=False):
        if not isinstance(row, dict):
            raise ValueError(f'{path}: expected component object')
        identity = _identity(row, path)
        if identity is None:
            return
        if result_file and path.parent.name != identity:
            raise ValueError(f'{path}: component directory does not match id')
        directory = artifacts / identity
        if directory.is_symlink():
            raise ValueError(f'{path}: component directory must not be a symlink')
        source = directory / 'source'
        if source.exists() or source.is_symlink():
            return
        status = row.get('status')
        if status in _UNFINISHED:
            if result_file and row.get('exit_status') is not None:
                raise ValueError(f'{path}: unfinished record claims a terminal exit')
            return
        if status not in (None, 'completed', 'failed', 'blocked'):
            raise ValueError(f'{path}: invalid component status')
        blocked = status == 'blocked'
        if not blocked and row.get('source_view_removed') is not True:
            return
        if row.get('source_commit', aggregate.get('driver_commit')) != source_commit:
            raise ValueError(f'{path}: source commit mismatch')
        if row.get('blob_sha256', blob_sha_by_variant[row['variant']]) != blob_sha_by_variant[row['variant']]:
            raise ValueError(f'{path}: component blob checksum mismatch')
        relevant = 'scripts/core-' + row['component'].split('-', 1)[0] + '.py'
        recorded_drivers = row.get('driver_sha256')
        if blocked and 'driver_sha256' not in row:
            recorded_drivers = aggregate.get('drivers')
        _check_drivers(recorded_drivers, expected_drivers, relevant, path)
        if type(row.get('qualified')) is not bool or type(row.get('timed_out')) is not bool:
            raise ValueError(f'{path}: missing terminal qualification flags')
        actions = row.get('actions', [])
        if not isinstance(actions, list) or any(not isinstance(action, dict) for action in actions):
            raise ValueError(f'{path}: invalid VM action records')
        exit_status = row.get('exit_status')
        if 'exit_status' not in row or (exit_status is not None and type(exit_status) is not int):
            raise ValueError(f'{path}: invalid terminal exit status')
        if blocked:
            if exit_status is not None or actions or row['qualified'] or row['timed_out']:
                raise ValueError(f'{path}: blocked record claims execution or success')
        elif exit_status is None:
            if row['qualified'] or not row.get('error') or (not result_file and not actions):
                raise ValueError(f'{path}: null exit is not explicit blocked or terminal failure evidence')
        if row['qualified'] and (exit_status != 0 or row['timed_out'] or row.get('panic_detected')
                                 or row.get('error') or row.get('cleanup_error')):
            raise ValueError(f'{path}: qualification contradicts failure evidence')
        previous = completed.get(identity)
        if previous is not None:
            keys = ('exit_status', 'qualified', 'timed_out')
            if (any(previous[key] != row[key] for key in keys)
                    or (previous.get('status') == 'blocked') != blocked):
                raise ValueError(f'{path}: conflicting terminal records for {identity}')
        completed[identity] = dict(row, reused_from=str(path))

    for row in rows:
        if not isinstance(row, dict):
            raise ValueError(f'{record_path}: expected component object')
        identity = _identity(row, record_path)
        if identity is None:
            continue
        if identity in seen:
            raise ValueError(f'{record_path}: duplicate component id {identity}')
        seen.add(identity)
        retain(row, record_path)

    # Inspect names at one level only. Never enter source/cache/pair directories,
    # and never recursively search a source tree for unrelated result.json files.
    for directory in sorted(artifacts.iterdir()):
        if not directory.name.startswith(('k0-', 'k1-', 'k2-', 'k3-', 'k4-', 'k5-')):
            continue
        if directory.is_symlink():
            raise ValueError(f'{directory}: component directory must not be a symlink')
        if not directory.is_dir():
            continue
        result = directory / 'result.json'
        if result.is_symlink():
            raise ValueError(f'{result}: result must not be a symlink')
        if result.is_file():
            retain(_read_record(result), result, result_file=True)
    return completed
