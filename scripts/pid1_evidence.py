"""Backend-independent PID-1 probe evidence and source identity."""

import hashlib
import json
import os
from pathlib import Path

IMAGE_SHA256 = '4d43fde7f74e31cddcf1203d850d004d7792cfe603b6de1270eae731712c76c6'
PID1_RUNTIME_TIMEOUT_SECONDS = 1200
PID1_VM_TIMEOUT_SECONDS = 1260
PID1_TWO_HOP_TIMEOUT_SECONDS = 1200
PID1_NETWORK_PACKAGE_TIMEOUT_SECONDS = 1200
FINGERPRINT_INPUTS = (
    'Makefile', 'AGENTS.md', 'sources.lock.json', 'core', 'kernel', 'kmod',
    'tools', 'config', 'fixtures', 'scripts', 'tests', 'include', 'host', 'src',
)


def parse_status(path):
    """Read whitespace-separated key=value fields without inventing missing values."""
    path = Path(path)
    values = {}
    if path.exists():
        for line in path.read_text(errors='replace').splitlines():
            for field in line.split():
                if '=' in field:
                    key, value = field.split('=', 1)
                    values[key] = value
    return values


def parse_network_package(path):
    path = Path(path)
    statuses = {}
    required_result = None
    if path.exists():
        for line in path.read_text(errors='replace').splitlines():
            fields = line.split()
            if len(fields) >= 3 and fields[0] == 'NETWORK_PACKAGE_STATUS' and fields[2].isdigit():
                statuses[fields[1]] = int(fields[2])
            elif len(fields) == 2 and fields[0] == 'NETWORK_PACKAGE_REQUIRED_RESULT' and fields[1].isdigit():
                required_result = int(fields[1])
    required = ('getent', 'resolvectl', 'dig', 'dns_udp_1_1_1_1', 'wget', 'curl_https',
                'apt_update', 'apt_install_sl', 'dpkg_sl')
    return dict(statuses=statuses, required_result=required_result,
                passed=required_result == 0 and all(statuses.get(name) == 0 for name in required))


def source_fingerprint(root, selected=(), environment=None):
    """Hash source/config/driver bytes, effective flags and selected sealed inputs.

    Generated native objects and caches are not source. Selected blobs/bundles
    are hashed separately, including all manifests and effective configurations.
    """
    root = Path(root)
    digest = hashlib.sha256()

    def add(label, data):
        label = label.encode()
        digest.update(len(label).to_bytes(8, 'big'))
        digest.update(label)
        digest.update(len(data).to_bytes(8, 'big'))
        digest.update(data)

    def files(candidate, generated=False):
        if candidate.is_file():
            yield candidate
        elif candidate.is_dir():
            for directory, children, names in os.walk(candidate):
                children[:] = sorted(name for name in children if name not in
                                     ('.git', '__pycache__') and
                                     (generated or name != 'build' or Path(directory) / name == root / 'core/build'))
                for name in sorted(names):
                    path = Path(directory) / name
                    if not generated and (path.suffix in ('.pyc', '.o', '.ko', '.kld', '.a', '.d')
                                          or path == root / 'tools/lklctl/lklctl'
                                          or name in ('.depend', 'export_syms')):
                        continue
                    if path.is_file():
                        yield path

    for name in FINGERPRINT_INPUTS:
        candidate = root / name
        if not candidate.exists():
            add(name, b'<missing>')
        for path in files(candidate):
            add(str(path.relative_to(root)), path.read_bytes())
    for index, candidate in enumerate(selected):
        candidate = Path(candidate)
        if not candidate.exists():
            raise FileNotFoundError(candidate)
        for path in files(candidate, generated=True):
            relative = path.relative_to(candidate) if candidate.is_dir() else Path(candidate.name)
            add(f'selected/{index}/{relative}', path.read_bytes())
    environment = os.environ if environment is None else environment
    for key in sorted(environment):
        if key.startswith(('LKL_', 'K6_', 'CORE_', 'KVM_')) or key in (
                'CC', 'CXX', 'LD', 'CFLAGS', 'CPPFLAGS', 'CXXFLAGS', 'LDFLAGS', 'MAKEFLAGS'):
            add('environment/' + key, environment[key].encode())
    return digest.hexdigest()


def native_trace_coverage(text, *, expected_from=1, require_events=True):
    """Validate concatenated, real v15 `lklctl trace --from` JSONL batches.

    Ring overwrite totals are not reader loss: a streaming reader can retain
    every event even after old slots roll over. Lost tickets, sequence gaps,
    BUSY-slot drops, disabled/unknown schemas and incomplete batches fail.
    `dropped` is required in every v15 trace_end: BUSY drops take no ticket.
    `not_ready` counts a retriable unfinished writer, not a dropped event.
    """
    cursor = expected_from
    build_id = None
    last_written = 0
    batch = None
    count = batches = total = 0
    allowed = {'syscall', 'syscall_error', 'linux_process_fork',
               'linux_process_exec', 'linux_process_exit', 'linux_thread_exit',
               'linux_process_fault'}
    for line_number, line in enumerate(text.splitlines(), 1):
        try:
            row = json.loads(line)
        except json.JSONDecodeError as error:
            raise ValueError(f'trace line {line_number}: invalid JSON') from error
        if not isinstance(row, dict):
            raise ValueError('trace record must be a JSON object')
        event = row.get('event')
        if event == 'trace_meta':
            if batch is not None:
                raise ValueError('trace batch has no trace_end')
            if (row.get('enabled') is not True or type(row.get('schema')) is not int
                    or row['schema'] != 1 or row.get('event_size') != 128
                    or type(row.get('ring_events')) is not int or row['ring_events'] <= 0):
                raise ValueError('trace is absent, disabled or has an unsupported schema')
            identity = row.get('build_id')
            if (not isinstance(identity, str) or len(identity) != 64
                    or any(c not in '0123456789abcdef' for c in identity)):
                raise ValueError('trace build identity is absent')
            if build_id is not None and identity != build_id:
                raise ValueError('trace build identity changed')
            for field in ('written', 'overwritten', 'first_seq'):
                if type(row.get(field)) is not int or row[field] < 0:
                    raise ValueError('trace metadata lacks ' + field)
            if row['first_seq'] > cursor:
                raise ValueError('trace coverage was overwritten before collection')
            build_id = identity
            last_written = row['written']
            batch = row
            count = 0
        elif event == 'trace_end':
            if batch is None:
                raise ValueError('trace_end without metadata')
            if (type(row.get('from')) is not int or row['from'] != cursor - count
                    or type(row.get('next_seq')) is not int or row['next_seq'] != cursor
                    or type(row.get('events')) is not int or row['events'] != count
                    or type(row.get('lost')) is not int or row['lost'] != 0
                    or type(row.get('dropped')) is not int or row['dropped'] != 0
                    or type(row.get('not_ready')) is not int or row['not_ready'] < 0):
                raise ValueError('trace coverage lost events or has an inconsistent cursor/count')
            batches += 1
            batch = None
        else:
            if batch is None or event not in allowed:
                raise ValueError('trace event is absent, unknown or outside a batch')
            if type(row.get('seq')) is not int or row['seq'] != cursor:
                raise ValueError('trace sequence gap, duplicate or reordering')
            cursor += 1
            count += 1
            total += 1
    if batch is not None or batches == 0 or cursor <= last_written or (require_events and total == 0):
        raise ValueError('trace coverage is incomplete or empty')
    return dict(enabled=True, schema=1, build_id=build_id, batches=batches,
                events=total, first_seq=expected_from, next_seq=cursor, lost=0, dropped=0)
