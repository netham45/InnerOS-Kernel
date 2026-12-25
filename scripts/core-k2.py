#!/usr/bin/env python3
"""Native VM-only K2 qualification and shared K3/K4 driver support.

Every command and assertion has a JSON status. Unsupported core operations or
missing observability are explicit blockers, never inferred successes.
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import shlex
import shutil
import subprocess
import sys
import tempfile
import time

ROOT = Path(__file__).resolve().parents[1]
HARNESS = ROOT / 'scripts/kvm-kmod.py'
sys.path.insert(0, str(ROOT / 'scripts/kvm-kmod'))
from recovery_budget import RUN_RECOVERY_BUDGET_SECONDS
GUEST = '/home/builder/lkl-kernel'
ROOT_SHA = '4d43fde7f74e31cddcf1203d850d004d7792cfe603b6de1270eae731712c76c6'
ASM_FIXTURES = ('hello', 'ext_user_mm', 'systemd_service_proof', 'linux_signal_frame', 'process_timer_abi', 'ext_user_lifecycle', 'tty_pty_abi', 'socket_abi')
C_FIXTURES = ('kmod_init', 'kmod_endpoint_probe', 'kmod_threads', 'kmod_fork_provenance', 'kmod_mm_revoke', 'kmod_mm_dirty', 'reap_exit', 'k5_setup', 'desktop_guest')


def native_core_test_flag(verified_header):
    """Select the native build mode from the authenticated blob's flag bit."""
    return int.from_bytes(verified_header[16:20], 'little') & 1


class Failure(RuntimeError):
    pass


class Blocked(Failure):
    pass


def objects(text):
    result = []
    for line in text.splitlines():
        start = line.find('{')
        if start < 0:
            continue
        try:
            value, _ = json.JSONDecoder().raw_decode(line[start:])
        except ValueError:
            continue
        if isinstance(value, dict):
            result.append(value)
    return result


def lease_trip_events(text):
    return [row for row in objects(text) if row.get('event') == 'core_lease_trip']


def sha(path):
    with Path(path).open('rb') as stream:
        return hashlib.file_digest(stream, 'sha256').hexdigest()


def halt_failure_capture_command(ctl_path):
    """Guest shell script run after a refused/failed `lklctl halt`, BEFORE unload/reset destroys the evidence: the ring (core_quiesce / proc_fini
    lines), core/lease/tasks/census snapshots and every kernel thread's stack.  `snapshot core --threads` (any state, newer blobs; a harmless usage error on older ones) dumps the host thread table with each thread's wait channel into the ring; `snapshot core` runs FIRST: on a non-RUNNING core it writes the per-thread
    wait-channel dump (lkl_host_threads_dump) into the ring, which `logs` then reads.  Each part is bounded and never fails the script (exit 0)."""
    ctl = shlex.quote(ctl_path)
    return ('for c in "snapshot core" "snapshot core --threads" "snapshot lease" "status" "state" "snapshot tasks" "snapshot census" "logs"; do '
            'printf "\\nDIAG_CAPTURE %s\\n" "$c"; timeout -s KILL 8 ' + ctl + ' $c 2>&1 | head -c 4000000; done; '
            'printf "\\nDIAG_CAPTURE procstat\\n"; timeout -s KILL 8 procstat -kka 2>&1 | head -c 400000; true')


class Qualification:
    def __init__(self, stage):
        self.stage = stage
        self.planned = []
        self.completed = []
        self.attempted = set()
        self.gate_failures = []
        self.timeout_events = 0
        self.any_timeout = False
        self.ledger = None
        self.loaded = False
        self.booted = False
        self.guest_ready = False
        self.fixture_dir_linux = '/mnt/fixtures'
        self.console_text = ''
        self.lease_trips = []

    def record_lease_trips(self, text):
        for event in lease_trip_events(text):
            if event not in self.lease_trips:
                self.lease_trips.append(event)

    def emit(self, row):
        row.setdefault('exit_status', 0)
        row.setdefault('timed_out', False)
        if row['timed_out']:
            self.any_timeout = True
            self.timeout_events += 1
        row.update(stage=self.stage, tier=self.args.tier, slot=self.args.slot,
                   ncpus=getattr(self.args, 'ncpus', None), blob_sha256=self.blob_sha, timestamp=time.time())
        self.ledger.write(json.dumps(row, sort_keys=True) + '\n')
        self.ledger.flush()
        print(json.dumps(row, sort_keys=True), flush=True)

    def check(self, step, condition, details=None, blocked=False):
        self.attempted.add(step)
        self.emit(dict(kind='assertion', step=step, ok=bool(condition), details=details,
                       exit_status=0 if condition else 1, blocked=bool(blocked and not condition)))
        if not condition:
            raise (Blocked if blocked else Failure)(step + (': ' + str(details) if details else ''))
        if step not in self.completed:
            self.completed.append(step)

    def gate(self, step, action):
        """Record an independent gate without hiding failures in later gates."""
        self.attempted.add(step)
        timeouts = self.timeout_events
        failures_before = len(self.gate_failures)
        try:
            action()
        except (Failure, OSError, ValueError, KeyError, IndexError, TypeError) as error:
            failure = dict(step=step, error=str(error), blocked=isinstance(error, Blocked))
            self.gate_failures.append(failure)
            self.emit(dict(kind='gate', ok=False, exit_status=1,
                           timed_out=self.timeout_events != timeouts, **failure))
            return False
        if len(self.gate_failures) != failures_before:
            self.emit(dict(kind='gate', step=step, ok=False, exit_status=1,
                           error='Nested gates failed', timed_out=self.timeout_events != timeouts))
            return False
        self.emit(dict(kind='gate', step=step, ok=True,
                       timed_out=self.timeout_events != timeouts))
        if step not in self.completed:
            self.completed.append(step)
        return True

    def invoke(self, step, action, *extra, limit=600, required=True):
        if action == 'up' and getattr(self.args, 'smp', None) is not None:
            extra += ('--smp', self.args.smp)
        command = [sys.executable, str(HARNESS), action, '--slot', str(self.args.slot), '--host', self.args.host, *map(str, extra)]
        started = time.monotonic()
        try:
            result = subprocess.run(command, cwd=ROOT, capture_output=True, text=True, timeout=limit)
            status, stdout, stderr, timed_out = result.returncode, result.stdout, result.stderr, False
        except subprocess.TimeoutExpired as error:
            status, stdout, stderr, timed_out = None, error.stdout or '', error.stderr or '', True
            if isinstance(stdout, bytes): stdout = stdout.decode(errors='replace')
            if isinstance(stderr, bytes): stderr = stderr.decode(errors='replace')
        except OSError as error:
            status, stdout, stderr, timed_out = None, '', str(error), False
        records = objects(stdout)
        guest = next((row for row in reversed(records) if 'exit_status' in row), None)
        timed_out |= bool(guest and guest.get('timed_out'))
        self.any_timeout |= timed_out
        self.emit(dict(kind='command', step=step, command=command, exit_status=status,
                       timed_out=timed_out, stdout=stdout, stderr=stderr, guest=guest,
                       elapsed_seconds=time.monotonic() - started))
        bad = status != 0 or timed_out or guest is None or guest.get('exit_status') != 0 or guest.get('panic_detected')
        if bad and required:
            raise Failure(step)
        return guest or dict(exit_status=status, timed_out=timed_out, stdout=stdout, stderr=stderr)

    def run(self, step, command, limit=120, required=True, *, setup_transport=False):
        setup = ('--setup-transport',) if setup_transport else ()
        return self.invoke(step, 'run', *setup, '--timeout', str(limit), '--', command,
                           limit=limit + RUN_RECOVERY_BUDGET_SECONDS, required=required)

    def control(self, step, *arguments, required=True):
        if arguments[:1] == ('boot',) and getattr(self.args, 'ncpus', None) is not None:
            arguments += ('--ncpus', self.args.ncpus)
        row = self.run(step, shlex.join([self.ctl_path, *map(str, arguments)]), required=False)
        parsed = objects(row.get('stdout', ''))
        if required and (row.get('exit_status') != 0 or row.get('timed_out') or row.get('panic_detected')):
            text = row.get('stdout', '') + row.get('stderr', '')
            unsupported = any(word in text.lower() for word in ('not implemented', 'enosys', 'usage:'))
            raise (Blocked if unsupported else Failure)(step + ': ' + text[-3000:])
        return parsed

    def spawn(self, step, path, *argv, expected_errno=0, console=True):
        stdio = ['--console'] if console else []
        rows = self.control(step, 'spawn', *stdio, path, *argv, required=expected_errno == 0)
        row = next((value for value in reversed(rows) if value.get('operation') == 'spawn'), None)
        self.check(step + '-result', row is not None, rows, blocked=True)
        self.check(step + '-linux-errno', row.get('linux_errno') == expected_errno, row)
        if expected_errno:
            self.check(step + '-no-pid', row.get('pid', 0) <= 0, row)
            return 0
        self.check(step + '-linux-pid', isinstance(row.get('pid'), int) and row['pid'] > 1, row)
        return row['pid']

    def terminate(self, step, pid):
        snapshot = self.snapshot(step + '-tasks', kind='tasks')
        native_pids = sorted({entry['bsd_pid'] for entry in snapshot.get('entries', [])
                              if (entry.get('linux_tgid') == pid or entry.get('linux_pid') == pid)
                              and isinstance(entry.get('bsd_pid'), int) and entry['bsd_pid'] > 1})
        for native_pid in native_pids:
            self.run(step + '-kill-' + str(native_pid), '/bin/kill -9 ' + str(native_pid),
                     required=False)
        rows = self.control(step + '-wait', 'wait', '--nohang', pid, required=False)
        waited = next((row for row in rows if row.get('operation') == 'wait'), None)
        self.check(step + '-reaped', waited is not None and
                   (waited.get('pid') == pid or waited.get('linux_errno') == 10),
                   dict(linux_pid=pid, native_pids=native_pids, wait=rows))

    def wait(self, step, pid, expected_status=0):
        deadline = time.monotonic() + 120
        while True:
            # Draining between WNOHANG calls prevents a full stdout ring from
            # deadlocking a fixture that the controller is trying to wait for.
            self.logs(step + '-console')
            rows = self.control(step, 'wait', '--nohang', str(pid))
            row = next((value for value in reversed(rows) if value.get('operation') == 'wait'), None)
            self.check(step + '-result', row is not None, rows, blocked=True)
            self.check(step + '-linux-errno', row.get('linux_errno') == 0, row)
            if row.get('pid') != 0:
                self.logs(step + '-final-console')
                self.check(step + '-status', row.get('pid') == pid and
                           (expected_status is None or row.get('status') == expected_status), row)
                return row
            if time.monotonic() >= deadline:
                self.any_timeout = True
                self.emit(dict(kind='deadline', step=step, linux_pid=pid, exit_status=None, timed_out=True))
                raise Failure(step + ': Linux WAIT deadline exceeded')
            time.sleep(0.1)

    def console(self, step, action, text=None):
        arguments = ['console', action]
        if text is not None:
            arguments.append(text)
        rows = self.control(step, *arguments)
        row = next((value for value in reversed(rows) if value.get('operation') == 'console'), None)
        self.check(step + '-schema', isinstance(row, dict) and isinstance(row.get('out_len'), int)
                   and isinstance(row.get('data_hex'), str), rows, blocked=True)
        self.check(step + '-errno', row.get('errno') == 0, row)
        return row

    def console_write(self, step, text):
        row = self.console(step, 'write-in', text)
        self.check(step + '-accepted', row['out_len'] == len(text.encode()), row)

    def logs(self, step):
        output = self.work + '/kernel.log'
        self.run(step + '-truncate', ': > ' + shlex.quote(output))
        self.control(step, 'logs', '--output', output)
        kernel = self.run(step + '-read', 'cat ' + shlex.quote(output)).get('stdout', '')
        if self.stage.lower() == 'k5' and self.core_test:
            self.record_lease_trips(kernel)
        # PID 1 and plain SPAWN inherit /dev/console too, before any SPAWN
        # explicitly requests CONSOLE-backed stdio.
        for action in ('read-out', 'read-err'):
            while True:
                row = self.console(step + '-' + action, action)
                data = bytes.fromhex(row['data_hex'])
                self.check(step + '-' + action + '-length', len(data) == row['out_len'], row)
                self.console_text += data.decode(errors='replace')
                if not data:
                    break
        return kernel + '\n' + self.console_text

    def snapshot(self, step, kind='census'):
        kind = 'tasks' if kind == 'census' else kind
        rows = self.control(step, 'snapshot', kind)
        values = [row for row in rows if row.get('operation') != 'result']
        self.check(step + '-typed-payload', bool(values), 'Typed SNAPSHOT JSON unavailable', blocked=True)
        row = values[-1]
        if kind == 'tasks':
            self.check(step + '-task-entries', isinstance(row.get('entries'), list), row, blocked=True)
        return row

    def endpoint(self, step, pid):
        snap = self.snapshot(step, 'tasks')
        entries = [entry for entry in snap['entries'] if entry.get('linux_pid') == pid or entry.get('linux_tgid') == pid]
        self.check(step + '-endpoint-present', bool(entries), snap, blocked=True)
        return next((entry for entry in entries if entry.get('linux_pid') == pid), entries[0])

    def inspect_endpoint(self, step, endpoint):
        needed = ('bsd_pid', 'linux_pid', 'uid', 'gid', 'euid', 'egid', 'initial_resident_pages')
        self.check(step + '-schema', all(name in endpoint for name in needed), endpoint, blocked=True)
        pid = int(endpoint['bsd_pid'])
        process = self.run(step + '-parent', f'ps -p {pid} -o pid= -o ppid= -o uid= -o gid= -o comm=')
        lines = process.get('stdout', '').splitlines()
        self.check(step + '-one-process', len(lines) == 1, process)
        fields = lines[0].split()
        self.check(step + '-ps-fields', len(fields) >= 5, fields)
        parent = int(fields[1])
        parent_row = self.run(step + '-kproc', f'ps -p {parent} -o comm=')
        self.check(step + '-parent-lkl', parent_row.get('stdout', '').strip().strip('[]') == 'lkl', parent_row)
        self.check(step + '-boot-credentials', all(endpoint[name] == self.boot_credentials[name] for name in ('uid','gid','euid','egid')), endpoint)
        self.check(step + '-native-boot-credentials',
                   int(fields[2]) == self.boot_credentials['euid'] and int(fields[3]) == self.boot_credentials['egid'], process)
        self.check(step + '-initial-empty-pmap', endpoint['initial_resident_pages'] == 0, endpoint)
        descriptors = self.run(step + '-procstat-f', f'procstat -f {pid}')
        descriptor_rows = [line for line in descriptors.get('stdout', '').splitlines() if line.strip()]
        # RFCFDG empties the descriptor table (no numbered fds).  cwd and root are vnode references every FreeBSD process has, not
        # descriptors; they are allowed only when they point at "/" (a process that holds anything else is a real leak).
        body = [row.split() for row in descriptor_rows[1:]]
        bad_descriptors = [row for row in body if len(row) < 3 or not (row[2] in ('cwd', 'root') and row[-1] == '/')]
        self.check(step + '-no-bsd-descriptors', bool(descriptor_rows) and 'FD' in descriptor_rows[0] and not bad_descriptors,
                   dict(rows=descriptor_rows, unexpected=bad_descriptors))
        maps = self.run(step + '-procstat-v', f'procstat -v {pid}')
        map_rows = [line.split() for line in maps.get('stdout', '').splitlines()[1:] if line.strip()]
        # Exactly one native placeholder is permitted. Linux pages are pmap-only.
        self.check(step + '-only-placeholder', len(map_rows) == 1, maps)
        self.check(step + '-placeholder-bounds-schema', all(key in endpoint for key in ('placeholder_start','placeholder_end')), endpoint, blocked=True)
        try:
            lo, hi = int(map_rows[0][1], 16), int(map_rows[0][2], 16)
        except (ValueError, IndexError):
            raise Failure(step + '-procstat-map-format')
        self.check(step + '-placeholder-bounds', lo == endpoint['placeholder_start'] and hi == endpoint['placeholder_end'], maps)
        return dict(process=process, descriptors=descriptors, maps=maps)

    def assert_no_helpers(self, step):
        # Kernel-owned comm only: argv inspection could fault an endpoint's
        # MAP_NOFAULT placeholder. No endpoint memory is read from FreeBSD.
        tree = self.run(step, 'ps -axo pid,ppid,comm')
        offenders = [line for line in tree.get('stdout', '').splitlines() if re.search(r'(?i)(runner|supervisor|lkl-translated|\blkld\b)', line)]
        self.check(step + '-no-runner-supervisor', not offenders, offenders)
        self.check(step, True, tree)

    def local(self, step, command):
        try:
            result = subprocess.run(command, cwd=ROOT, capture_output=True, text=True, timeout=300)
            row = dict(kind='local-command', step=step, command=command, exit_status=result.returncode, timed_out=False, stdout=result.stdout, stderr=result.stderr)
        except subprocess.TimeoutExpired:
            self.any_timeout = True
            row = dict(kind='local-command', step=step, command=command, exit_status=None, timed_out=True)
        self.emit(row)
        if row['exit_status'] != 0 or row['timed_out']:
            raise Failure(step)
        return row

    def build_fixtures(self):
        asm_names = {
            'k2': ('hello', 'ext_user_mm', 'systemd_service_proof'),
            'k3': ('linux_signal_frame', 'process_timer_abi'),
            'k4': ('hello', 'ext_user_lifecycle'),
            'k5': ('tty_pty_abi', 'socket_abi'),
            'smoke': ('hello', 'ext_user_mm', 'systemd_service_proof', 'linux_signal_frame', 'process_timer_abi', 'tty_pty_abi', 'socket_abi'),
            'mm4k': ('systemd_service_proof', 'hello'),
            'hostview': ('systemd_service_proof', 'hello'),
            'thrash': ('systemd_service_proof', 'hello'),
            'blkprobe': ('systemd_service_proof', 'hello'),
            'guestblk': ('systemd_service_proof', 'hello'),
            'xstate': ('systemd_service_proof', 'hello'),
            'diskstall': ('systemd_service_proof', 'hello'),
            'vmastorm': ('systemd_service_proof', 'hello'),
            'sigfault': ('systemd_service_proof', 'hello'),
            'swapint': ('systemd_service_proof', 'hello'),
            'swapout': ('systemd_service_proof', 'hello'),
            'fsbase': ('systemd_service_proof', 'hello'),
        }.get(self.stage.lower(), ASM_FIXTURES)
        c_names = {
            'k2': ('kmod_init', 'kmod_endpoint_probe'),
            'k3': ('kmod_init', 'kmod_threads'),
            'k4': ('kmod_init', 'kmod_fork_provenance', 'kmod_mm_revoke', 'kmod_mm_dirty', 'reap_exit'),
            'k5': ('kmod_init', 'k5_setup', 'desktop_guest'),
            'smoke': ('kmod_init', 'kmod_endpoint_probe', 'kmod_threads', 'kmod_fork_provenance', 'reap_exit', 'k5_setup'),
            'mm4k': ('kmod_init', 'page_probe', 'cow_stress', 'fork_race', 'fault_loop', 'guard_grow', 'file_map', 'futex_mmap_race', 'shared_dirty_race', 'page_dirty_race', 'page_shared_growth'),
            'hostview': ('kmod_init', 'host_view_probe'),
            'thrash': ('kmod_init', 'thrash_probe'),
            'blkprobe': ('kmod_init', 'blk_probe'),
            'guestblk': ('kmod_init', 'guestblk_probe'),
            'xstate': ('kmod_init', 'xstate_fork', 'xstate_ia32'),
            'diskstall': ('kmod_init', 'stall_probe'),
            'vmastorm': ('kmod_init', 'vma_fault_storm'),
            'sigfault': ('kmod_init', 'sigfault_wine'),
            'swapint': ('kmod_init', 'swap_integrity'),
            'swapout': ('kmod_init', 'swapout_probe'),
            'fsbase': ('kmod_init', 'fsbase_stress'),
        }.get(self.stage.lower(), C_FIXTURES)
        # Per-run directory: concurrent qualification runs (other slots/agents, other stages) must never share the fixture
        # binaries or fixtures.ext4 (one run's rebuild raced another's sync: every SPAWN then failed ENOENT).  Removed at exit.
        directory = ROOT / 'build/core-qualification/fixture-runs' / f'{self.stage.lower()}-slot{self.args.slot}-{os.getpid()}'
        directory.mkdir(parents=True, exist_ok=True)
        self.fixture_run_dir = directory
        cc = shutil.which('gcc') or shutil.which('cc')
        formatter = shutil.which('mke2fs')
        tools = {'cc': cc, 'mke2fs': formatter}
        if asm_names:
            clang = shutil.which('clang') or shutil.which('clang-18')
            assembler = clang or cc
            linker = shutil.which('ld.lld') or shutil.which('ld.lld-18') or shutil.which('ld')
            tools.update(assembler=assembler, linker=linker)
        self.check('fixture-build-tools', all(tools.values()), tools, blocked=True)
        provenance = dict(fixtures={}, toolchain={})
        for name, tool in tools.items():
            version = self.local('toolchain-' + name, [tool, '-V' if name == 'mke2fs' else '--version'])
            provenance['toolchain'][name] = version.get('stdout','') + version.get('stderr','')
        with tempfile.TemporaryDirectory(prefix='core-fixture-root-', dir=directory) as temporary:
            fixture_root = Path(temporary) / 'fixtures'
            fixture_root.mkdir()
            for name in (*asm_names, *c_names):
                suffix = '.S' if name in ASM_FIXTURES else '.c'
                source = ROOT / 'fixtures' / (name + suffix)
                self.check('fixture-source-' + name, source.is_file(), str(source), blocked=True)
                output = directory / (name + '-linux')
                if suffix == '.S':
                    obj = directory / (name + '.o')
                    asm_flags = ['--target=x86_64-unknown-linux-gnu'] if clang else []
                    self.local('compile-' + name, [assembler, *asm_flags, '-c', str(source), '-o', str(obj)])
                    self.local('link-' + name, [linker, '-m', 'elf_x86_64', '-static', '--build-id=none', '-e', '_start', '-z', 'noexecstack', str(obj), '-o', str(output)])
                else:
                    command = [cc, '-std=gnu11', '-O2', '-g', '-static', '-pthread', '-fno-pie', '-no-pie', '-Wall', '-Wextra']
                    if name == 'kmod_threads': command += ['-mavx2']
                    # 32-bit and freestanding: no 32-bit libc needed on the build host.
                    if name == 'xstate_ia32': command = [cc, '-m32', '-march=i686', '-mno-sse', '-O2', '-ffreestanding', '-fno-pie', '-no-pie', '-fno-stack-protector', '-nostdlib', '-static', '-Wall', '-Wextra']
                    if name == 'desktop_guest': command += ['-I', str(ROOT / 'src/lkl')]
                    if name in ('fsbase_stress', 'sigfault_wine'): command += ['-fno-stack-protector']   # the thread moves its own FS base: no canary reads through a moved %fs
                    if name == 'wine32_sim': command += ['-fno-stack-protector', '-fcf-protection=none']   # its signal handler runs before libc's FS base is back
                    self.local('build-' + name, [*command, str(source), '-o', str(output)])
                output.chmod(0o755)
                shutil.copy2(output, fixture_root / output.name)
                provenance['fixtures'][name] = dict(source=str(source.relative_to(ROOT)), source_sha256=sha(source), binary_sha256=sha(output), bytes=output.stat().st_size)
            payload = directory / 'fixtures.ext4'
            with payload.open('wb') as stream:
                stream.truncate(64 * 1024 * 1024)
            self.local('format-fixture-disk', [formatter, '-q', '-t', 'ext4', '-F', '-d', temporary, str(payload)])
        provenance['include_sha256'] = sha(ROOT / 'include/linux_x86_syscalls.h')
        provenance['image_sha256'] = sha(payload)
        (directory / 'provenance.json').write_text(json.dumps(provenance, indent=2) + '\n')
        self.emit(dict(kind='fixture-provenance', step='fixtures-built', provenance=provenance))
        return payload.relative_to(ROOT)

    def setup(self):
        header = ROOT / self.relative_bundle / 'core/include/lkl_core_abi.h'
        self.check('boot-root-mount-capability', 'LKL_BOOT_F_MOUNT_ROOT' in header.read_text(),
                   'Published BOOT must mount the root and extra disk before PID 1', blocked=True)
        payload = self.build_fixtures()
        # up_args: gate-specific `up` options (K5 gives EVERY gate the same hostfwd so any order of gates on one slot is accepted)
        self.invoke('vm-up', 'up', '--tier', self.args.tier, *getattr(self, 'up_args', ()), '--timeout', '300')
        self.guest_ready = True
        self.invoke('stage-inputs', 'stage-inputs', '--timeout', '600', limit=660)
        self.invoke('sync-native-and-fixtures', 'sync', 'kmod/lkl_loader', 'tools/lklctl',
                    'kernel/arch/lkl/include/uapi/asm/host_ops.h', self.relative_bundle, self.relative_blob, payload)
        guest_bundle = GUEST + '/' + str(self.relative_bundle)
        self.run('install-matching-bundle',
                 f'mkdir -p {GUEST} && cp -R {shlex.quote(guest_bundle + "/.")} {GUEST}/', setup_transport=True)
        self.run('build-native', f'cd {GUEST}/kmod/lkl_loader && make clean && make LKL_CORE_TEST={self.core_test} && make -C {GUEST}/tools/lklctl clean all', 300, setup_transport=True)
        image = shlex.quote(self.args.root_image)
        self.run('verify-root-image', f'test "$(sha256 -q {image})" = {shlex.quote(self.args.root_sha256)}', 600)
        self.run('prepare-private-scratch', f'mkdir -p {self.work} && cp {GUEST}/{payload} {self.work}/scratch.ext4 && chmod 600 {self.work}/scratch.ext4 && sync', 300, setup_transport=True)
        credentials = self.run('boot-controller-credentials', 'id -u; id -g; id -ru; id -rg').get('stdout','').splitlines()
        self.check('boot-credential-record', len(credentials) == 4 and all(value.isdecimal() for value in credentials), credentials)
        self.boot_credentials = dict(uid=int(credentials[2]), gid=int(credentials[3]), euid=int(credentials[0]), egid=int(credentials[1]))
        self.run('install-blob', f'install -m 600 {shlex.quote(GUEST + "/" + str(self.relative_blob))} /boot/modules/lkl-core.bin', setup_transport=True)
        self.run('load-module', f'kldload {GUEST}/kmod/lkl_loader/lkl_loader.ko')
        self.loaded = True
        self.control('init-attach', 'init')
        boot = ['boot', '--ram-mib', str(self.args.ram_mib),
                '--cmdline', self.args.cmdline, '--init', self.args.init,
                '--mount-root', '--root-disk', '0', '--root-fstype', 'ext4',
                '--mount', '1:ext4:/mnt', '--disk-ro', self.args.root_image,
                '--disk-rw', self.work + '/scratch.ext4']
        if self.stage.lower() == 'k5' and self.core_test:
            boot += ['--lease-watchdog-ms', '1500']
        boot += os.environ.get('K2_BOOT_EXTRA', '').split()      # exploratory drivers only (e.g. core-fastpath.py --fastcall)
        init_arguments = [self.args.init]
        if self.stage.lower() == 'k2':
            init_arguments += ['--service', self.fixture_dir_linux + '/systemd_service_proof-linux']
        if self.stage.lower() == 'k5' and self.args.init == '/mnt/fixtures/kmod_init-linux':
            init_arguments.append('--core-dumps')
        for argument in init_arguments:
            boot += ['--init-arg', argument]
        self.control('boot', *boot)
        self.booted = True
        rows = self.control('boot-state', 'state')
        self.check('core-running', any(row.get('operation') == 'state' and row.get('state') == 2 for row in rows), rows)
        deadline = time.monotonic() + 30
        while True:
            console = self.logs('pid1-ready-console')
            ready = [row for row in objects(console) if row.get('fixture') == 'kmod_init' and row.get('event') == 'ready']
            if ready:
                self.check('linux-pid1-ready', ready[-1].get('ok') is True and ready[-1].get('linux_pid') == 1, ready[-1])
                break
            if time.monotonic() >= deadline:
                self.check('linux-pid1-ready', False, 'PID 1 readiness marker missing: ' + console[-4000:], blocked=True)
            time.sleep(0.2)
        self.assert_no_helpers('process-tree-before')

    def execute(self, callback):
        parser = argparse.ArgumentParser(description=__doc__)
        parser.add_argument('--slot', type=int, choices=range(1,7), default=1)
        parser.add_argument('--tier', choices=('11','11.0','14','14m','11d','14d'), default='14')
        parser.add_argument('--host', default='kvmhost')
        parser.add_argument('--smp', type=int, choices=range(1, 9), metavar='N',
                            help='FreeBSD VM vCPUs, 1..8 (default: 2)')
        parser.add_argument('--blob', type=Path, default=Path('build/core-test/lkl-core.bin'))
        parser.add_argument('--root-image', default='/home/builder/lkl-inputs/rootfs.base.ext4')
        parser.add_argument('--root-sha256', default=ROOT_SHA)
        parser.add_argument('--ram-mib', type=int, default=256)
        parser.add_argument('--ncpus', type=int, choices=range(1, 9), metavar='N',
                            help='LKL CPUs, 1..8 (default: leave boot unchanged)')
        parser.add_argument('--cmdline', default='loglevel=7')
        parser.add_argument('--init', default='/mnt/fixtures/kmod_init-linux')
        parser.add_argument('--output', type=Path, default=ROOT / ('artifacts/core-' + self.stage + '.jsonl'))
        self.args = parser.parse_args()
        if self.args.ram_mib < 64:
            parser.error('ram-mib must be at least 64')
        if not re.fullmatch('[0-9a-f]{64}', self.args.root_sha256):
            parser.error('root-sha256 must be 64 lowercase hex digits')
        blob = self.args.blob.resolve()
        try:
            self.relative_blob = blob.relative_to(ROOT)
        except ValueError:
            parser.error('blob must be inside repository')
        if not blob.is_file(): parser.error('blob does not exist')
        with blob.open('rb') as stream:
            header = stream.read(24)
        if len(header) != 24 or int.from_bytes(header[:8], 'little') != 0x0045524F434C4B4C:
            parser.error('invalid core blob magic')
        self.core_test = native_core_test_flag(header)
        self.blob_sha = sha(blob)
        bundle = blob.parent / 'bundle'
        manifest_path = bundle / 'manifest.json'
        if not manifest_path.is_file():
            parser.error('blob must have a matching immutable bundle/manifest.json')
        manifest = json.loads(manifest_path.read_text())
        if manifest.get('blob_sha256') != self.blob_sha:
            parser.error('blob SHA does not match immutable header bundle')
        expected_files = dict(manifest['files'])
        addendum_path = bundle / 'addendum.json'
        addendum = json.loads(addendum_path.read_text()) if addendum_path.is_file() else None
        if addendum is not None:
            for name, expected in addendum['files'].items():
                if name in expected_files and expected_files[name] != expected:
                    parser.error('conflicting bundle addendum hash: ' + name)
                expected_files[name] = expected
        for name, expected in expected_files.items():
            if sha(bundle / name) != expected:
                parser.error('immutable header bundle hash mismatch: ' + name)
        self.relative_bundle = bundle.relative_to(ROOT)
        # Published build paths can be overwritten by another build mid-run.
        # Bank the identified bytes and their matching headers before any VM work.
        frozen = ROOT / 'build/core-qualification' / self.blob_sha
        frozen.mkdir(parents=True, exist_ok=True)
        frozen_blob = frozen / 'lkl-core.bin'
        if not frozen_blob.exists():
            shutil.copy2(blob, frozen_blob)
        if sha(frozen_blob) != self.blob_sha:
            parser.error('blob changed while banking qualification inputs')
        frozen_bundle = frozen / 'bundle'
        if not frozen_bundle.exists():
            shutil.copytree(bundle, frozen_bundle)
        frozen_manifest = json.loads((frozen_bundle / 'manifest.json').read_text())
        if frozen_manifest.get('blob_sha256') != self.blob_sha:
            parser.error('banked header bundle belongs to another blob')
        # An authenticated addendum can complete a previously banked bundle
        # without replacing any of its original frozen headers.
        if addendum is not None:
            for name in addendum['files']:
                destination = frozen_bundle / name
                if not destination.exists():
                    destination.parent.mkdir(parents=True, exist_ok=True)
                    shutil.copy2(bundle / name, destination)
            shutil.copy2(addendum_path, frozen_bundle / 'addendum.json')
        for name, expected in expected_files.items():
            if sha(frozen_bundle / name) != expected:
                parser.error('header bundle changed while banking inputs: ' + name)
        self.relative_blob = frozen_blob.relative_to(ROOT)
        self.relative_bundle = frozen_bundle.relative_to(ROOT)
        self.work = GUEST + '/build/core-' + self.stage + '-' + str(time.time_ns())
        self.ctl_path = GUEST + '/tools/lklctl/lklctl'
        self.args.output.parent.mkdir(parents=True, exist_ok=True)
        error = None
        blocked = False
        with self.args.output.open('a') as self.ledger:
            try:
                self.setup()
                callback(self)
            except (Failure, OSError, ValueError, KeyError, IndexError, TypeError) as failure:
                error = str(failure)
                blocked = isinstance(failure, Blocked)
            finally:
                if self.gate_failures and error is None:
                    error = 'Independent gates failed: ' + ', '.join(item['step'] for item in self.gate_failures)
                    blocked = all(item['blocked'] for item in self.gate_failures)
                console = ''
                if error and self.loaded:
                    try:
                        console = self.logs('failure-console')
                        self.emit(dict(kind='diagnostic', step='failure-console-capture', console=console))
                    except (Failure, OSError, ValueError) as log_error:
                        self.emit(dict(kind='diagnostic', step='failure-console-capture',
                                       exit_status=1, error=str(log_error)))
                if error and self.loaded:
                    # A failed gate (a stuck boot, probes that never connect): bank the guest's state NOW, while it is still stuck and before HALT
                    # changes it (HALT itself can hang on a wedged guest): per-thread wait channels (snapshot core first), lease, tasks, census, ring, stacks.
                    capture = self.run('failure-capture-before-halt', halt_failure_capture_command(self.ctl_path), 60, required=False)
                    if self.stage.lower() == 'k5' and self.core_test:
                        self.record_lease_trips(capture.get('stdout', ''))
                if self.loaded:
                    halt = self.run('cleanup-halt', shlex.join([self.ctl_path, 'halt']), 180, required=False)
                    if halt.get('exit_status') != 0:
                        # A refused/failed HALT: bank what the core knows BEFORE the unload/reset destroys it (ring incl. the core_quiesce event with the lease
                        # owner, lease/task/census snapshots, every kernel thread's stack).
                        capture = self.run('cleanup-halt-failure-capture', halt_failure_capture_command(self.ctl_path), 60, required=False)
                        if self.stage.lower() == 'k5' and self.core_test:
                            self.record_lease_trips(capture.get('stdout', ''))
                    if self.stage.lower() == 'k5' and self.core_test:
                        # Read after HALT too: a hold may trip while HALT is waiting.
                        ring = self.run('lease-watchdog-after-halt',
                                        shlex.join([self.ctl_path, 'logs']), required=False)
                        self.record_lease_trips(ring.get('stdout', ''))
                        self.emit(dict(kind='diagnostic', step='lease-watchdog-trips',
                                       events=self.lease_trips, threshold_ms=1500,
                                       exit_status=ring.get('exit_status')))
                        if ring.get('exit_status') != 0 and error is None:
                            error = 'lease-watchdog-ring-capture'
                        if self.lease_trips and error is None:
                            error = 'lease-watchdog-trip'
                    if error and callable(getattr(self, 'crash_capture_hook', None)):
                        try:
                            self.crash_capture_hook(console)
                        except (OSError, ValueError, subprocess.SubprocessError) as capture_error:
                            self.emit(dict(kind='diagnostic', step='linux-core-capture',
                                           exit_status=1, error=str(capture_error)))
                    unload = self.run('cleanup-unload', 'kldunload lkl_loader', required=False)
                    if unload.get('exit_status') == 0:
                        self.loaded = False
                    if not error and (halt.get('exit_status') != 0 or self.loaded): error = 'cleanup-halt-or-unload'
                if not self.loaded and self.guest_ready:
                    self.run('cleanup-private-scratch', 'rm -f ' + shlex.quote(self.work + '/scratch.ext4'), required=False)
                self.emit(dict(kind='summary', qualified=error is None, blocked=blocked, failure=error,
                               completed=self.completed, attempted=sorted(self.attempted),
                               gate_failures=self.gate_failures,
                               not_executed=[step for step in self.planned if step not in self.attempted],
                               exit_status=int(error is not None), timed_out=self.any_timeout))
        run_dir = getattr(self, 'fixture_run_dir', None)
        if run_dir is not None:
            shutil.rmtree(run_dir, ignore_errors=True)
        return int(error is not None)


def k2(q):
    deadline = time.monotonic() + 30
    while True:
        service_console = q.logs('service-proof-console')
        service_rows = [row for row in objects(service_console)
                        if row.get('fixture') == 'kmod_init' and row.get('event') == 'service_exit']
        if service_rows:
            service = service_rows[-1]
            q.check('service-proof-exit', service.get('ok') is True and
                    service.get('wait_status') == 0 and service.get('exit_status') == 0, service)
            q.check('service-proof-file', service.get('proof_valid') is True, service)
            child = service.get('child_linux_pid')
            births = [row for row in objects(service_console)
                      if row.get('fixture') == 'kmod_init' and row.get('event') == 'service_child'
                      and row.get('linux_pid') == child]
            q.check('service-proof-parentage', isinstance(child, int) and child > 1
                    and service.get('child_linux_ppid') == 1
                    and any(row.get('linux_ppid') == 1 for row in births), service_rows + births)
            break
        if time.monotonic() >= deadline:
            q.any_timeout = True
            q.emit(dict(kind='deadline', step='service-proof-exit', exit_status=None,
                        timed_out=True, console=service_console))
            raise Failure('service-proof-exit: PID 1 did not report child completion')
        time.sleep(0.2)
    # Record the independent PID-1 service and plain-SPAWN memory proofs
    # before exercising explicit CONSOLE stdio.
    mm = q.spawn('spawn-mm', q.fixture_dir_linux + '/ext_user_mm-linux', console=False)
    q.wait('ext-user-mm', mm)
    q.check('ext-user-mm-exit', True)
    hello = q.spawn('spawn-hello', q.fixture_dir_linux + '/hello-linux')
    q.wait('hello', hello)
    q.check('hello-exit', True)
    console = q.logs('hello-console')
    q.check('hello-console', 'hello\n' in console.replace('\r\n','\n'), console)
    q.check('linux-pids', hello > 1, hello)
    before = q.snapshot('dispatch-before', 'core')
    token = 'k2-linux-read0\n'
    q.console_write('linux-read0-input', token)
    probe = q.spawn('spawn-endpoint-probe', q.fixture_dir_linux + '/kmod_endpoint_probe-linux', '30')
    endpoint = q.endpoint('live-endpoint', probe)
    q.inspect_endpoint('endpoint', endpoint)
    q.check('endpoint-provenance', True)
    q.check('boot-credentials', True)
    q.wait('endpoint-probe', probe)
    console = q.logs('endpoint-console')
    proofs = [row for row in objects(console) if row.get('fixture') == 'kmod_endpoint_probe' and row.get('event') == 'ready']
    q.check('linux-read0', any(row.get('linux_pid') == probe and row.get('read0_result') == len(token.encode()) and row.get('read0_errno') == 0 and row.get('ok') is True for row in proofs), proofs)
    after = q.snapshot('dispatch-after', 'core')
    for key in ('vec_syscalls','vec_syscall_read0'):
        q.check('dispatch-schema-' + key, key in before and key in after, dict(before=before,after=after), blocked=True)
        q.check('dispatch-delta-' + key, after[key] > before[key], dict(before=before[key],after=after[key]))
    q.check('dispatch-counters', True)
    missing_before = q.snapshot('missing-before', 'core')
    q.spawn('missing-path', '/definitely-not-present/core-k2-missing', expected_errno=2)
    q.check('missing-path-enoent', True)
    missing_after = q.snapshot('missing-after', 'core')
    for key in ('proc_endpoints_created', 'proc_fork1_calls'):
        q.check('process-counter-schema-' + key, key in missing_before and key in missing_after, dict(before=missing_before,after=missing_after), blocked=True)
        q.check('missing-path-unchanged-' + key, missing_before[key] == missing_after[key], dict(before=missing_before[key],after=missing_after[key]))
    q.check('no-process-for-missing-path', True)
    q.assert_no_helpers('process-tree-after')
    q.check('no-runner-supervisor', True)


if __name__ == '__main__':
    qualification = Qualification('k2')
    qualification.planned = ['hello-exit', 'hello-console', 'linux-pids', 'ext-user-mm-exit', 'service-proof-exit', 'service-proof-file', 'service-proof-parentage', 'dispatch-counters', 'linux-read0', 'endpoint-provenance', 'boot-credentials', 'missing-path-enoent', 'no-process-for-missing-path', 'no-runner-supervisor']
    sys.exit(qualification.execute(k2))
