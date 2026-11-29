#!/usr/bin/env python3
"""Run plan K1 in an isolated native FreeBSD VM; never run on a console.

The test mode requires a real LKL_CORE_TEST=1 blob; --production requires a
real LKL_CORE_TEST=0 blob. Both require an authenticated Ubuntu image
already in the guest, and mke2fs/e2fsck on the workstation (or --scratch-image). The canonical image is
hashed, copied, and opened read-only. Every subprocess retains its real status;
unimplemented core operations stop qualification rather than synthesizing PASS.
"""
import argparse
import base64
import gzip
import shutil
import tempfile
import hashlib
import json
from pathlib import Path
import shlex
import subprocess
import sys
import time

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'scripts/kvm-kmod'))
from recovery_budget import RUN_RECOVERY_BUDGET_SECONDS
HARNESS = ROOT / 'scripts/kvm-kmod.py'
GUEST = '/home/builder/lkl-kernel'
HOST_E2FSCK = shutil.which('e2fsck') or '/usr/sbin/e2fsck'
HOST_MKE2FS = shutil.which('mke2fs') or '/usr/sbin/mke2fs'
QUALIFICATION_ROOT_SHA256 = '4d43fde7f74e31cddcf1203d850d004d7792cfe603b6de1270eae731712c76c6'


class Failure(RuntimeError):
    pass


def objects(text):
    values = []
    for line in text.splitlines():
        try:
            value = json.loads(line)
        except json.JSONDecodeError:
            continue
        if isinstance(value, dict):
            values.append(value)
    return values


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--slot', type=int, choices=range(1, 7), default=2)
    p.add_argument('--tier', choices=('11', '11.0', '14', '11d', '14d', '14m'), default='14')
    p.add_argument('--host', default='kvmhost')
    p.add_argument('--smp', type=int, choices=range(1, 9), metavar='N',
                   help='FreeBSD VM vCPUs, 1..8 (default: 2)')
    p.add_argument('--cycles', type=int, default=20)
    p.add_argument('--blob', type=Path, default=Path('build/core-test/lkl-core.bin'))
    p.add_argument('--production', action='store_true',
                   help='Use a production blob: BOOT, mounted Ubuntu VFS through a Linux spawn, HALT/RESET and unload')
    p.add_argument('--alloc-audit', action='store_true',
                   help='Enable private production allocation audit and retain each post-HALT ring')
    p.add_argument('--native-export', type=Path,
                   help='Matching private kmod/lkl_loader and tools/lklctl sources to build in the guest')
    p.add_argument('--debug', action='store_true', help='Record a non-qualifying diagnostic run')
    p.add_argument('--root-image', default='/home/builder/lkl-inputs/rootfs.base.ext4',
                   help='Authenticated canonical image in the guest (never modified)')
    p.add_argument('--root-sha256', required=True, help='Expected authenticated canonical raw-image SHA256')
    p.add_argument('--scratch-image', help='Optional existing ext4 image in the guest, copied before use')
    p.add_argument('--ram-mib', type=int, default=256)
    p.add_argument('--ncpus', type=int, choices=range(1, 9), metavar='N',
                   help='LKL CPUs, 1..8 (default: leave boot unchanged)')
    p.add_argument('--boot-extra', default='', help='Extra `lklctl boot` options (e.g. "--gpu /tmp none --snd /tmp none": bridge devices present at every boot of the cycles)')
    p.add_argument('--cmdline', default='loglevel=7')
    p.add_argument('--output', type=Path, default=ROOT / 'artifacts/core-k1.jsonl')
    p.add_argument('--memguard', action='store_true',
                   help='Guest runs the KLKLMEMGUARD kernel: set vm.memguard.desc=lkl before loading the module (fails the run if absent)')
    p.add_argument('--skip-live', action='store_true',
                   help='Skip the live-endpoint/SNAPSHOT/SPAWN cases (a run without them is never qualified)')
    p.add_argument('--live-only', action='store_true',
                   help='Diagnostic test-blob run of live HALT and live DEAD drain only (requires --debug)')
    p.add_argument('--only-case', choices=('spawn-missing',),
                   help='Diagnostic run of the named test-blob case only (requires --debug)')
    args = p.parse_args()
    if args.cycles < 1 or args.ram_mib < 64:
        p.error('cycles must be positive and ram-mib at least 64')
    if args.cycles < 20 and not args.debug:
        p.error('qualification requires at least 20 cycles; use --debug for a shorter diagnostic run')
    if args.live_only and (not args.debug or args.production or args.skip_live):
        p.error('--live-only requires --debug with a test blob and without --skip-live')
    if args.only_case and (not args.debug or args.production or args.skip_live or args.live_only):
        p.error('--only-case requires --debug with a test blob and without --skip-live/--live-only')
    if args.alloc_audit and (not args.debug or not args.production):
        p.error('--alloc-audit requires --debug --production')
    if len(args.root_sha256) != 64 or any(c not in '0123456789abcdef' for c in args.root_sha256):
        p.error('--root-sha256 must be 64 lowercase hex digits')
    if not args.debug and args.root_sha256 != QUALIFICATION_ROOT_SHA256:
        p.error('qualification requires the authenticated stage-inputs image; other images require --debug')
    blob = args.blob.resolve() if args.blob.is_absolute() else (ROOT / args.blob).resolve()
    try:
        relative = blob.relative_to(ROOT)
    except ValueError:
        p.error('--blob must be inside the repository for slot-scoped sync')
    if not blob.is_file():
        p.error(f'missing blob: {blob}')
    # The selected mode must match the frozen blob's test flag. This is
    # identification, not a substitute for the independent blob closure gate.
    image_data = blob.read_bytes()
    header = image_data[:24]
    if len(header) != 24 or int.from_bytes(header[:8], 'little') != 0x0045524F434C4B4C:
        p.error('invalid blob magic')
    if bool(int.from_bytes(header[16:20], 'little') & 1) == args.production:
        p.error('K1 --production requires LKL_CORE_TEST=0; test mode requires LKL_CORE_TEST=1')
    blob_hash = hashlib.sha256(image_data).hexdigest()
    del image_data
    bundle = blob.parent / 'bundle'
    try:
        manifest = json.loads((bundle / 'manifest.json').read_text())
        if manifest['blob_sha256'] != blob_hash:
            raise ValueError('bundle belongs to a different blob')
        for name, expected in manifest['files'].items():
            path = bundle / name
            if not path.resolve().is_relative_to(bundle.resolve()):
                raise ValueError('bundle contains an invalid path')
            if hashlib.sha256(path.read_bytes()).hexdigest() != expected:
                raise ValueError(f'bundle header hash mismatch: {name}')
    except (OSError, KeyError, ValueError) as error:
        p.error(f'missing or mismatched frozen ABI bundle: {error}')
    bundle_relative = bundle.relative_to(ROOT)
    native_export = None
    if args.native_export:
        source = args.native_export.resolve() if args.native_export.is_absolute() else (ROOT / args.native_export).resolve()
        try:
            native_export = source.relative_to(ROOT)
        except ValueError:
            p.error('--native-export must be inside the repository for slot-scoped sync')
        if not (source / 'kmod/lkl_loader/Makefile').is_file() or not (source / 'tools/lklctl/Makefile').is_file():
            p.error('--native-export requires matching kmod/lkl_loader and tools/lklctl sources')
    args.output.parent.mkdir(parents=True, exist_ok=True)
    work = GUEST + '/build/core-k1-' + str(time.time_ns())
    ctl = GUEST + '/tools/lklctl/lklctl'
    loaded = False
    images_ready = False
    guest_ready = False
    any_timeout = False
    failure = None
    completed = []
    live_cases = ([] if args.production or args.skip_live else
                  [args.only_case] if args.only_case else
                  ['live-halt', 'live-dead-drain'] if args.live_only else
                  ['live-halt', 'live-dead-drain', 'snapshots', 'spawn-missing'])
    planned = ([] if args.live_only or args.only_case else [f'cycle-{n}' for n in range(args.cycles)]) + live_cases
    if not args.production and not args.live_only and not args.only_case:
        planned += ['fault-bug', 'fault-null', 'fault-gp']
    with args.output.open('a') as ledger:
        def emit(record):
            record.update(tier=args.tier, slot=args.slot, blob=str(relative), blob_sha256=blob_hash,
                          ncpus=args.ncpus,
                          blob_kind='production' if args.production else 'test')
            record['root_sha256'] = args.root_sha256
            record['run_kind'] = 'debug' if args.debug else 'qualification'
            ledger.write(json.dumps(record, sort_keys=True) + '\n')
            ledger.flush()
            print(json.dumps(record, sort_keys=True), flush=True)

        def invoke(step, action, *extra, timeout=600, required=True, payload=False):
            nonlocal any_timeout
            command = [sys.executable, str(HARNESS), action, '--slot', str(args.slot),
                       '--host', args.host, *map(str, extra)]
            started = time.monotonic()
            timed_out = False
            try:
                result = subprocess.run(command, cwd=ROOT, capture_output=True, text=True, timeout=timeout)
                status, stdout, stderr = result.returncode, result.stdout, result.stderr
            except subprocess.TimeoutExpired as error:
                status, timed_out = None, True
                stdout = error.stdout or ''
                stderr = error.stderr or ''
                if isinstance(stdout, bytes): stdout = stdout.decode(errors='replace')
                if isinstance(stderr, bytes): stderr = stderr.decode(errors='replace')
            except OSError as error:
                status, stdout, stderr = None, '', str(error)
            any_timeout |= timed_out
            candidates = [v for v in objects(stdout) if 'exit_status' in v]
            guest = candidates[-1] if candidates else None
            record = dict(kind='command', step=step, command=command, exit_status=status,
                          timed_out=timed_out, elapsed_seconds=time.monotonic() - started,
                          stdout=stdout, stderr=stderr, guest=guest)
            if payload:
                # the guest's stdout is a file image (gzip+base64): the ledger keeps its size and digest, never the bytes
                def digest(text):
                    return dict(payload_bytes=len(text), payload_sha256=hashlib.sha256(text.encode()).hexdigest())
                record['stdout'] = digest(stdout)
                if guest is not None:
                    record['guest'] = {**guest, 'stdout': digest(guest.get('stdout', ''))}
            emit(record)
            bad = timed_out or status != 0 or (guest is not None and
                  (guest.get('exit_status') != 0 or guest.get('timed_out') or guest.get('panic_detected')))
            if action == 'run' and guest is None:
                bad = True
            if bad and required:
                raise Failure(step)
            return guest, not bad

        def run(step, command, limit=120, required=True, payload=False):
            return invoke(step, 'run', '--timeout', limit, '--', command,
                          timeout=limit + RUN_RECOVERY_BUDGET_SECONDS, required=required, payload=payload)

        def control(step, *arguments, limit=120):
            if arguments[:1] == ('boot',) and args.ncpus is not None:
                arguments += ('--ncpus', args.ncpus)
            guest, _ = run(step, shlex.join([ctl, *map(str, arguments)]), limit)
            return objects(guest.get('stdout', ''))

        def failure_diagnostics(step):
            # Take evidence before HALT/RESET/reload can erase the failing state and ring.
            for kind in ('core', 'tasks', 'census'):
                run(step + '-snapshot-' + kind, shlex.join([ctl, 'snapshot', kind]), required=False)
            run(step + '-procstat', 'procstat -kka', required=False)
            run(step + '-ring', shlex.join([ctl, 'logs']), required=False)
        def host_e2fsck(image_bytes):
            """e2fsck -fn of the guest's scratch image, on the workstation.  Returns (exit status, output)."""
            with tempfile.TemporaryDirectory(prefix='core-k1-fsck-') as directory:
                path = Path(directory) / 'scratch.ext4'
                path.write_bytes(image_bytes)
                result = subprocess.run([HOST_E2FSCK, '-fn', str(path)], capture_output=True, text=True)
                return result.returncode, result.stdout + result.stderr

        def e2fsck_scratch(step):
            """Permanent integrity check: after a clean HALT the scratch image must be a consistent ext4 (e2fsck -fn exits 0)."""
            guest, ok = run(step + '-fetch-scratch', f'gzip -c {work}/scratch.ext4 | b64encode -r scratch', 300, required=False, payload=True)
            try:
                image_bytes = gzip.decompress(base64.b64decode((guest or {}).get('stdout', '')))
            except (ValueError, OSError, EOFError):
                image_bytes = b''
            status, output = host_e2fsck(image_bytes) if image_bytes else (None, 'could not fetch the scratch image')
            clean = ok and status == 0
            emit(dict(kind='assertion', step=step + '-e2fsck-scratch', ok=bool(clean), e2fsck_exit=status, bytes=len(image_bytes),
                      sha256=hashlib.sha256(image_bytes).hexdigest(), output=output[-1500:]))
            if not clean:
                raise Failure(step + '-e2fsck-scratch')

        def expect_state(step, expected):
            records = control(step, 'state')
            states = [r for r in records if r.get('operation') == 'state']
            if not states or states[-1].get('state') != expected:
                emit(dict(kind='assertion', step=step, expected_state=expected, observed=states, ok=False))
                raise Failure(step + '-unexpected-state')

        def expect_build(step):
            if 'build_id' not in manifest:
                return  # Pre-provenance immutable snapshots have no runtime ID.
            records = control(step, 'snapshot', 'build')
            identities = [record.get('build_id') for record in records if record.get('kind') == 'build']
            matched = bool(identities) and identities[-1] == manifest['build_id']
            emit(dict(kind='assertion', step=step, expected_build_id=manifest['build_id'],
                      observed_build_ids=identities, ok=matched))
            if not matched:
                raise Failure(step + '-unexpected-build-id')
        def irq_lease_check(step):
            if args.production:
                return
            snapshots = [r for r in control(step, 'snapshot', 'core') if r.get('kind') == 'core']
            core = snapshots[-1] if snapshots else {}
            fields = {name: core.get(name) for name in
                      ('irq_lease_violations', 'irq_lease_concurrent', 'irq_lease_free', 'irq_lease_caller')}
            passed = bool(snapshots) and (fields['irq_lease_violations'] in (None, 0))
            emit(dict(kind='assertion', step=step + '-irq-lease-clean', ok=passed, irq_lease=fields))
            if not passed:
                raise Failure(step + '-irq-lease-clean')


        try:
            vm_args = ['--smp', args.smp] if args.smp is not None else []
            invoke('vm-up', 'up', '--tier', args.tier, *vm_args, '--timeout', '300')
            guest_ready = True
            fixtures_rel = None
            if not args.scratch_image:
                # The scratch ext4 (with the spinning utime probe) is built HERE, on the workstation: 11.x guests have no
                # mke2fs/debugfs/e2fsck, and the integrity check below also runs here.
                fixture_dir = ROOT / 'build/core-k1-fixtures'
                content = fixture_dir / 'scratch-content'
                content.mkdir(parents=True, exist_ok=True)
                if not args.production and not args.skip_live and not args.live_only and not args.only_case:
                    built = subprocess.run(['gcc', '-static', '-O2', '-Wall', '-o', str(content / 'utime_probe'),
                                            str(ROOT / 'fixtures/ps5-syscall-bench/utime_probe.c')], capture_output=True, text=True)
                    emit(dict(kind='command', step='build-utime-probe', exit_status=built.returncode, stderr=built.stderr))
                    if built.returncode != 0:
                        raise Failure('build-utime-probe')
                image = fixture_dir / 'scratch.ext4'
                image.unlink(missing_ok=True)
                with image.open('wb') as stream:
                    stream.truncate(64 * 1024 * 1024)
                made = subprocess.run([HOST_MKE2FS, '-q', '-t', 'ext4', '-F', '-d', str(content), str(image)], capture_output=True, text=True)
                emit(dict(kind='command', step='build-scratch-image', exit_status=made.returncode, stderr=made.stderr))
                if made.returncode != 0:
                    raise Failure('build-scratch-image')
                fixtures_rel = fixture_dir.relative_to(ROOT)
            invoke('sync-inputs', 'sync', 'kmod/lkl_loader', 'tools/lklctl', relative, bundle_relative,
                   *([fixtures_rel] if fixtures_rel else []),
                   *([native_export] if native_export else []))
            frozen = shlex.quote(GUEST + "/" + str(bundle_relative))
            overlay = f'mkdir -p {GUEST} && cp -R {frozen}/. {GUEST}/'
            if native_export:
                exported = shlex.quote(GUEST + '/' + str(native_export))
                overlay += (f' && cp -R {exported}/kmod/lkl_loader/. {GUEST}/kmod/lkl_loader/'
                            f' && cp -R {exported}/tools/lklctl/. {GUEST}/tools/lklctl/')
                # Exported native sources must consume the blob's sealed SDK too.
                overlay += f' && cp -R {frozen}/. {GUEST}/'
            run('install-frozen-abi', overlay)
            run('build-native', f'cd {GUEST}/kmod/lkl_loader && make clean && '
                f'make LKL_CORE_TEST={0 if args.production else 1} && '
                f'make -C {GUEST}/tools/lklctl clean all', 300)
            root = shlex.quote(args.root_image)
            scratch = shlex.quote(args.scratch_image) if args.scratch_image else None
            prepare = (f'set -eu; mkdir -p {work}; test ! -e {work}/canonical.sha256; '
                       f'sha256 -q {root} > {work}/canonical.sha256; '
                       f'test \"$(cat {work}/canonical.sha256)\" = {shlex.quote(args.root_sha256)}; '
                       f'cp {root} {work}/root.ext4; chmod 400 {work}/root.ext4; ')
            if scratch:
                prepare += f'cp {scratch} {work}/scratch.ext4; chmod 600 {work}/scratch.ext4'
            else:
                prepare += f'cp {GUEST}/build/core-k1-fixtures/scratch.ext4 {work}/scratch.ext4; chmod 600 {work}/scratch.ext4'
            prepare += f'; cat {work}/canonical.sha256'
            run('prepare-isolated-images', prepare, 600)
            images_ready = True
            # Keep the controller/headers usable after an unexpected VM panic:
            # recovery must not mistake an unflushed zero-length executable for success.
            run('install-blob', f'install -m 600 {shlex.quote(GUEST + "/" + str(relative))} /boot/modules/lkl-core.bin && sync')
            if args.memguard:
                run('memguard-on', 'sysctl vm.memguard.desc=lkl')
            run('load', f'kldload {GUEST}/kmod/lkl_loader/lkl_loader.ko')
            loaded = True
            control('init-attach', 'init')
            expect_build('running-build-identity')
            before, _ = run('kernel-identity-before', 'sysctl -n kern.boottime')
            boot_identity = before.get('stdout', '').strip()

            def boot(step):
                options = ['boot', '--ram-mib', args.ram_mib, '--cmdline', args.cmdline,
                           '--disk-ro', work + '/root.ext4', '--disk-rw', work + '/scratch.ext4']
                if args.production:
                    options += ['--mount-root', '--root-disk', 0, '--mount', '1:ext4:/mnt:nosuid,nodev',
                                '--init', '/bin/sleep', '--init-arg', '/bin/sleep', '--init-arg', '100000']
                if args.alloc_audit:
                    options.append('--alloc-audit')
                options += shlex.split(args.boot_extra)
                control(step, *options, limit=180)
                expect_state(step + '-running', 2)

            for cycle in range(0 if args.live_only or args.only_case else args.cycles):
                name = f'cycle-{cycle}'
                boot(name + '-boot')
                if args.production:
                    proof = ('cat /etc/os-release > /mnt/core-k1-prod-proof && '
                             'grep -q "ID=ubuntu" /mnt/core-k1-prod-proof')
                    spawned = control(name + '-vfs-spawn', 'spawn', '/bin/sh', '-c', proof)
                    children = [r for r in spawned if r.get('operation') == 'spawn']
                    child = children[-1] if children else {}
                    emit(dict(kind='assertion', step=name + '-spawned', ok=child.get('linux_errno') == 0
                              and child.get('pid', 0) > 1, spawn=child))
                    if child.get('linux_errno') != 0 or child.get('pid', 0) <= 1:
                        raise Failure(name + '-spawned')
                    waited = control(name + '-vfs-wait', 'wait', child['pid'])
                    results = [r for r in waited if r.get('operation') == 'wait']
                    result = results[-1] if results else {}
                    passed = result.get('linux_errno') == 0 and result.get('pid') == child['pid'] and result.get('status') == 0
                    emit(dict(kind='assertion', step=name + '-vfs-proof', ok=passed, wait=result))
                    if not passed:
                        raise Failure(name + '-vfs-proof')
                else:
                    records = control(name + '-os-release', 'test-vfs', 'read', '/root/etc/os-release')
                    reads = [r for r in records if r.get('operation') == 'test-vfs']
                    data = bytes.fromhex(reads[-1].get('data_hex', '')) if reads else b''
                    if b'ID=ubuntu' not in data and b'ID="ubuntu"' not in data:
                        raise Failure(name + '-os-release-not-ubuntu')
                    if (reads[-1].get('file_mode', 0) & 0o170000) != 0o100000:
                        raise Failure(name + '-os-release-not-regular')
                    control(name + '-scratch-fsync', 'test-vfs', 'write', '/scratch/core-k1-proof', 'core-k1-fsync-' + str(cycle))
                    control(name + '-stack-watermark', 'test-stack')
                control(name + '-log-drain', 'logs', '--output', work + '/' + name + '.log')
                irq_lease_check(name)
                control(name + '-halt', 'halt', limit=180)
                expect_state(name + '-halted', 4)
                if args.alloc_audit:
                    ring = work + '/' + name + '.post-halt.ring'
                    control(name + '-post-halt-ring', 'logs', '--output', ring)
                    run(name + '-post-halt-leaks', f"grep -a 'core: LEAK' {shlex.quote(ring)} || true")
                e2fsck_scratch(name)
                control(name + '-reset', 'reset')
                expect_state(name + '-reset-booting', 1)
                if args.alloc_audit:
                    ring = work + '/' + name + '.post-reset.ring'
                    control(name + '-post-reset-ring', 'logs', '--output', ring)
                    run(name + '-post-reset-leaks', f"grep -a 'core: LEAK' {shlex.quote(ring)} || true")
                completed.append(name)
            case_failures = []
            if live_cases:
                def check(step, ok, **detail):
                    emit(dict(kind='assertion', step=step, ok=bool(ok), **detail))
                    if not ok:
                        raise Failure(step)

                def snap(step, kind):
                    rows = [r for r in control(step, 'snapshot', kind) if r.get('kind') == kind]
                    check(step + '-present', rows, snapshot=kind)
                    return rows[-1]

                def live_boot(step, *extra):
                    control(step, 'boot', '--ram-mib', args.ram_mib, '--cmdline', args.cmdline,
                            '--disk-ro', work + '/root.ext4', '--disk-rw', work + '/scratch.ext4', '--mount-root', '--root-disk', 0,
                            '--mount', '1:ext4:/mnt:nosuid,nodev', '--init', '/bin/sleep', '--init-arg', '/bin/sleep',
                            '--init-arg', '100000', *extra, limit=180)
                    expect_state(step + '-running', 2)

                def spawn(step, *argv, required=True):
                    guest, ok = run(step, shlex.join([ctl, 'spawn', *argv]), required=required)
                    rows = [r for r in objects((guest or {}).get('stdout', '')) if r.get('operation') == 'spawn']
                    return rows[-1] if rows else {}

                def ring_events(step, tag):
                    path = f'{work}/{tag}.ring'
                    control(step + '-drain', 'logs', '--output', path)
                    guest, _ = run(step + '-events', f"grep -a '\"event\"' {path} || true")
                    return [r for r in objects(guest.get('stdout', '')) if 'event' in r]

                def halt_and_check(name, live_population):
                    irq_lease_check(name)
                    control(name + '-halt', 'halt', limit=180)
                    expect_state(name + '-halted', 4)
                    events = ring_events(name, name)
                    by = {}
                    for record in events:
                        by.setdefault(record['event'], []).append(record)
                    check(name + '-event-core_sync', by.get('core_sync') and all(r.get('result') == 0 for r in by['core_sync']), events=events)
                    mounts = by.get('core_mount_cleanup', [])
                    check(name + '-event-core_mount_cleanup',
                          [m.get('target') for m in mounts] == ['/mnt', '/'] and all(m.get('result') == 0 for m in mounts), mounts=mounts)
                    check(name + '-event-core_halt', by.get('core_halt') and by['core_halt'][-1].get('result') == 0
                          and by['core_halt'][-1].get('teardown') == 0
                          and by['core_halt'][-1].get('linux_halted') == (0 if live_population else 1), halt=by.get('core_halt'))
                    check(name + '-no-legacy-events', not any(r['event'].startswith('ubuntu_') for r in events))
                    e2fsck_scratch(name)
                    control(name + '-reset', 'reset')
                    expect_state(name + '-reset-booting', 1)

                def malloc_zero(step):
                    run(step, f'vmstat -m > {work}/malloc.txt && while read type inuse rest; do '
                              f'if [ "$type" = lkl ]; then test "$inuse" = 0 || exit 1; fi; done < {work}/malloc.txt')

                def run_case(case_name, body):
                    """A failed live case is recorded and the next one still runs (each starts from a recovered core)."""
                    if case_name not in live_cases:
                        return
                    try:
                        body()
                    except Failure as error:
                        case_failures.append(str(error))
                        emit(dict(kind='assertion', step=case_name + '-case-failed', ok=False, failure=str(error)))
                        failure_diagnostics(case_name + '-failure')
                        # back to a clean 'booting' core so the next case can BOOT: HALT/RESET whatever state it is in
                        run(case_name + '-recover-halt', shlex.join([ctl, 'halt']), 180, required=False)
                        run(case_name + '-recover-reset', shlex.join([ctl, 'reset']), 180, required=False)
                        if not loaded:
                            run(case_name + '-recover-reload', f'kldload {GUEST}/kmod/lkl_loader/lkl_loader.ko', required=False)
                            run(case_name + '-recover-attach', shlex.join([ctl, 'init']), required=False)

                # live-halt: PID 1 + a sleeper + a spinner, then HALT/RESET; lease knob off by default
                def case_live_halt():
                    live_boot('live-halt-boot')
                    sleeper = spawn('live-halt-spawn-sleeper', '/bin/sleep', '100000')
                    spinner = spawn('live-halt-spawn-spinner', '/bin/sh', '-c', 'while :; do :; done')
                    check('live-halt-spawned', sleeper.get('linux_errno') == 0 and spinner.get('linux_errno') == 0 and sleeper.get('pid', 0) > 1
                          and spinner.get('pid', 0) > 1, sleeper=sleeper, spinner=spinner)
                    run('live-halt-settle', 'sleep 3')
                    core = snap('live-halt-core', 'core')
                    check('live-halt-endpoints-live', core.get('proc_live', 0) >= 3, proc_live=core.get('proc_live'))
                    lease = snap('live-halt-lease-off', 'lease')
                    check('live-halt-lease-knob-off', lease.get('flags', 1) & 1 == 0 and lease.get('threshold_ms') == 0 and lease.get('samples') == 0
                          and lease.get('trips') == 0 and lease.get('holds_total', 0) > 0, lease=lease)
                    halt_and_check('live-halt', True)
                    completed.append('live-halt')
                run_case('live-halt', case_live_halt)

                # live-dead-drain: the same population, then a contained fault (DEAD) while the endpoints are alive; RESET must drain
                def case_live_dead():
                    nonlocal loaded
                    live_boot('live-dead-boot')
                    spawn('live-dead-spawn-sleeper', '/bin/sleep', '100000')
                    spawn('live-dead-spawn-spinner', '/bin/sh', '-c', 'while :; do :; done')
                    run('live-dead-settle', 'sleep 2')
                    irq_lease_check('live-dead')
                    control('live-dead-inject', 'test-fault', 'bug')
                    expect_state('live-dead-dead', 5)
                    run('live-dead-vm-alive', 'uptime && service sshd onestatus')
                    control('live-dead-reset', 'reset')
                    expect_state('live-dead-reset-booting', 1)
                    unloaded_record, _ = run('live-dead-unload', 'kldunload lkl_loader')
                    loaded = False
                    check('live-dead-unload-no-malloc-leak', 'lkl leaked memory on destroy' not in json.dumps(unloaded_record))
                    malloc_zero('live-dead-malloc-lkl-zero')
                    run('live-dead-reload', f'kldload {GUEST}/kmod/lkl_loader/lkl_loader.ko')
                    loaded = True
                    control('live-dead-reattach', 'init')
                    completed.append('live-dead-drain')
                run_case('live-dead-drain', case_live_dead)

                # snapshots: lease knob on, perf phases, utime of a spinning user-mode probe, shutdown events at HALT
                def case_snapshots():
                    live_boot('snapshots-boot', '--perf', '--lease-watchdog-ms', 100)
                    probe = spawn('snapshots-spawn-utime-probe', '/mnt/utime_probe', '/mnt/ut.json')
                    check('snapshots-probe-spawned', probe.get('linux_errno') == 0, probe=probe)
                    # Poll the probe's /mnt output in the launcher's chrooted mount namespace, not /root/mnt;
                    # the latter does not exist while --mount-root is active.
                    result = None
                    for attempt in range(45):
                        guest, ok = run(f'snapshots-probe-poll-{attempt}', shlex.join([ctl, 'test-vfs', 'read', '/mnt/ut.json']), required=False)
                        reads = [r for r in objects((guest or {}).get('stdout', '')) if r.get('operation') == 'test-vfs' and r.get('linux_errno') == 0]
                        if reads and reads[-1].get('data_hex'):
                            try:
                                result = json.loads(bytes.fromhex(reads[-1]['data_hex']).decode())
                            except ValueError:
                                result = None
                            if result:
                                break
                        run(f'snapshots-probe-wait-{attempt}', 'sleep 2')
                    check('snapshots-probe-finished', result, polls=attempt + 1)
                    lease = snap('snapshots-lease-on', 'lease')
                    check('snapshots-lease-armed', lease.get('flags', 0) & 1 == 1 and lease.get('threshold_ms') == 100 and lease.get('samples', 0) > 0
                          and lease.get('trips') == 0 and lease.get('holds_total', 0) > 0 and sum(lease.get('hist_count', [])) > 0, lease=lease)
                    perf = snap('snapshots-perf', 'perf')
                    phases = ('pre', 'ext', 'lease_wait', 'linux', 'post')
                    check('snapshots-perf-on', perf.get('flags') == 1 and perf.get('entries', {}).get('syscall', 0) > 0, flags=perf.get('flags'),
                          entries=perf.get('entries'))
                    check('snapshots-perf-phases-nonzero', all(perf.get(p, {}).get('sum_tsc', 0) > 0 and sum(perf.get(p, {}).get('hist', [])) > 0
                                                              and perf.get(p, {}).get('max_tsc', 0) > 0 for p in phases),
                          sums={p: perf.get(p, {}).get('sum_tsc') for p in phases})
                    halt_and_check('snapshots', True)
                    ticks = result.get('utime_after', 0) - result.get('utime_before', 0)
                    check('snapshots-utime-about-100-ticks-per-second', result.get('wall_ms', 0) >= 900 and 85 <= ticks <= 130,
                          ticks=ticks, probe=result)
                    completed.append('snapshots')
                run_case('snapshots', case_snapshots)

                # spawn-missing: ENOENT, and nothing was created
                def case_spawn_missing():
                    live_boot('spawn-missing-boot')
                    before = snap('spawn-missing-core-before', 'core')
                    missing = spawn('spawn-missing', '/nonexistent/image', required=False)
                    after = snap('spawn-missing-core-after', 'core')
                    check('spawn-missing-enoent', missing.get('linux_errno') == 2 and missing.get('pid', 0) == 0, spawn=missing)
                    for counter in ('proc_endpoints_created', 'proc_spawn_ok', 'proc_forks', 'proc_live'):
                        check('spawn-missing-' + counter + '-unchanged', after.get(counter) == before.get(counter), before=before.get(counter),
                              after=after.get(counter))
                    halt_and_check('spawn-missing', True)
                    completed.append('spawn-missing')
                run_case('spawn-missing', case_spawn_missing)

            for kind in (() if args.production or args.live_only or args.only_case else ('bug', 'null', 'gp')):
                name = 'fault-' + kind
                try:
                    boot(name + '-boot')
                    control(name + '-inject', 'test-fault', kind)
                    expect_state(name + '-dead', 5)
                    run(name + '-vm-alive', 'uptime && service sshd onestatus')
                    after, _ = run(name + '-kernel-identity', 'sysctl -n kern.boottime')
                    if after.get('stdout', '').strip() != boot_identity:
                        raise Failure(name + '-vm-rebooted')
                    control(name + '-reset', 'reset')
                    expect_state(name + '-reset-booting', 1)
                    unloaded_record, _ = run(name + '-unload', 'kldunload lkl_loader')
                    loaded = False
                    no_leak = 'lkl leaked memory on destroy' not in json.dumps(unloaded_record)
                    emit(dict(kind='assertion', step=name + '-unload-no-malloc-leak', ok=no_leak))
                    if not no_leak:
                        raise Failure(name + '-unload-malloc-leak')
                    malloc_file = work + '/' + name + '-malloc.txt'
                    run(name + '-malloc-lkl-zero',
                        f'vmstat -m > {malloc_file} && while read type inuse rest; do '
                        f'if [ "$type" = lkl ]; then test "$inuse" = 0 || exit 1; fi; done < {malloc_file}')
                    if kind != 'gp':
                        run(name + '-reload', f'kldload {GUEST}/kmod/lkl_loader/lkl_loader.ko')
                        loaded = True
                        control(name + '-reattach', 'init')
                        expect_build(name + '-build-identity')
                        expect_state(name + '-fresh-booting', 1)
                    completed.append(name)
                except Failure as error:
                    case_failures.append(str(error))
                    emit(dict(kind='assertion', step=name + '-case-failed', ok=False, failure=str(error)))
                    failure_diagnostics(name + '-failure')
                    # A failed assertion must not hide the other fault variants.
                    # Recover to BOOTING, including a module that was already unloaded.
                    if loaded:
                        run(name + '-recover-halt', shlex.join([ctl, 'halt']), 180, required=False)
                        run(name + '-recover-reset', shlex.join([ctl, 'reset']), 180, required=False)
                    else:
                        _, reloaded = run(name + '-recover-reload',
                                          f'kldload {GUEST}/kmod/lkl_loader/lkl_loader.ko',
                                          required=False)
                        loaded = reloaded
                        if reloaded:
                            run(name + '-recover-attach', shlex.join([ctl, 'init']), required=False)
            if case_failures and failure is None:
                failure = case_failures[0]
        except (Failure, OSError, ValueError) as error:
            failure = str(error)
            if loaded:
                failure_diagnostics('failure')
        finally:
            if loaded:
                # Cleanup is attempted but cannot turn a failed case into PASS.
                _, halted = run('cleanup-halt', shlex.join([ctl, 'halt']), 180, required=False)
                if not halted and failure is None: failure = 'cleanup-halt'
                unload_record, unloaded = run('unload', 'kldunload lkl_loader', required=False)
                if not unloaded and failure is None:
                    failure = 'unload'
                serial = '' if unload_record is None else json.dumps(unload_record)
                no_leak = 'lkl leaked memory on destroy' not in serial
                emit(dict(kind='assertion', step='unload-no-malloc-leak', ok=no_leak))
                if not no_leak and failure is None:
                    failure = 'unload-malloc-leak'
                if unloaded:
                    _, freed = run('malloc-lkl-zero',
                        f'vmstat -m > {work}/malloc.txt && while read type inuse rest; do '
                        f'if [ \"$type\" = lkl ]; then test \"$inuse\" = 0 || exit 1; fi; done < {work}/malloc.txt',
                        required=False)
                    if not freed and failure is None: failure = 'malloc-lkl-zero'
            if images_ready:
                _, unchanged = run('canonical-image-unchanged',
                    f'test "$(sha256 -q {shlex.quote(args.root_image)})" = "$(cat {work}/canonical.sha256)"', 600, required=False)
                if not unchanged and failure is None: failure = 'canonical-image-unchanged'
            if guest_ready and (not loaded or unloaded):
                run('remove-disposable-images', f'rm -f {work}/root.ext4 {work}/scratch.ext4', required=False)
            emit(dict(kind='summary', blob_sha=blob_hash,
                      qualified=failure is None and not args.debug and (args.production or not args.skip_live),
                      failure=failure, completed=completed, not_executed=[s for s in planned if s not in completed],
                      cycles_requested=args.cycles, exit_status=int(failure is not None), timed_out=any_timeout))
    return int(failure is not None)


if __name__ == '__main__':
    sys.exit(main())
