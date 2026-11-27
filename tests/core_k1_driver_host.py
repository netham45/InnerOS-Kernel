#!/usr/bin/env python3
"""Host test of scripts/core-k1.py: drives main() against an in-process simulation of the harness/guest (no VM) so every step,
assertion and ledger record of the driver - including the live cases - is executed.  Mutations of the simulated guest must fail the
matching assertion (and only then)."""
import hashlib, importlib.util, json, os, re, shlex, subprocess, sys, tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
spec = importlib.util.spec_from_file_location('k1', ROOT / 'scripts/core-k1.py')
k1 = importlib.util.module_from_spec(spec); spec.loader.exec_module(k1)
real_run = subprocess.run
fake_fsck = Path(tempfile.mkdtemp()) / 'e2fsck'
fake_fsck.write_text('#!/bin/sh\ngrep -q BAD "$2" && { echo "/ut.json: Inode checksum does not match inode"; exit 4; }\necho clean; exit 0\n')
fake_fsck.chmod(0o755)
k1.HOST_E2FSCK = str(fake_fsck)
failures = 0


def check(cond, what):
    global failures
    if not cond:
        failures += 1
        print('FAIL', what)


class Guest:
    def __init__(self, mutate=None):
        self.state = 0; self.files = {}; self.ring = {}; self.endpoints = 1; self.mutate = mutate or {}
        self.counters = dict(proc_endpoints_created=1, proc_spawn_ok=0, proc_forks=0, proc_live=1)
        self.perf_on = False; self.lease_knob = 0; self.events = []; self.ops = []

    def lklctl(self, argv):
        op = argv[0]; m = self.mutate; self.ops.append(op)
        if op == 'init': self.state = 1; return {'operation': 'state', 'state': 1}
        if op == 'state': return {'operation': 'state', 'state': self.state, 'dead_reason': 0, 'boot_generation': 1}
        if op == 'boot':
            self.perf_on = '--perf' in argv; self.lease_knob = int(argv[argv.index('--lease-watchdog-ms') + 1]) if '--lease-watchdog-ms' in argv else 0
            self.state = 2
            self.counters = dict(proc_endpoints_created=1, proc_spawn_ok=0, proc_forks=0, proc_live=1); self.events = []
            return {'operation': 'boot', 'ram_bytes': 1, 'ndisks': 2}
        if op == 'test-vfs':
            if argv[1] == 'read' and argv[2] == '/mnt/ut.json':
                self.polls = getattr(self, 'polls', 0) + 1
                if self.polls < 3: return {'operation': 'test-vfs', 'linux_errno': 2}
                return {'operation': 'test-vfs', 'linux_errno': 0, 'data_hex': json.dumps(dict(wall_ms=1000, clk_tck=100, utime_before=4, utime_after=4 + self.mutate.get('ticks', 100))).encode().hex()}
            if argv[1] == 'read': return {'operation': 'test-vfs', 'mode': 1, 'file_mode': 0o100644, 'data_hex': b'ID=ubuntu\n'.hex()}
            return {'operation': 'test-vfs', 'mode': 2}
        if op == 'test-stack': return {'operation': 'test-stack'}
        if op == 'logs':
            if '--output' in argv: self.ring[argv[argv.index('--output') + 1]] = list(self.events)
            return {'operation': 'logs'}
        if op == 'spawn':
            path = argv[1]
            if path.startswith('/nonexistent'):
                self.seen_missing = True
                if m.get('spawn_creates'): self.counters['proc_endpoints_created'] += 1
                return {'operation': 'spawn', 'pid': 0 if not m.get('spawn_pid') else 9, 'linux_errno': 2}
            self.counters['proc_endpoints_created'] += 1; self.counters['proc_spawn_ok'] += 1; self.counters['proc_live'] += 1
            return {'operation': 'spawn', 'pid': 40 + self.counters['proc_live'], 'linux_errno': 0}
        if op == 'wait':
            return {'operation': 'wait', 'pid': int(argv[1]), 'status': m.get('wait_status', 0), 'linux_errno': 0}
        if op == 'snapshot':
            kind = argv[1]
            if kind == 'core':
                irq = (dict(irq_lease_violations=m['irq_lease_violations'],
                            irq_lease_concurrent=2, irq_lease_free=3, irq_lease_caller=4)
                       if 'irq_lease_violations' in m else {})
                return dict(operation='snapshot', kind='core', **self.counters, **irq)
            if kind == 'lease':
                armed = self.lease_knob > 0
                return dict(operation='snapshot', kind='lease', flags=1 if armed else 0, threshold_ms=self.lease_knob, samples=5 if armed else 0,
                            trips=0, holds_total=0 if m.get('no_holds') else 100, hist_count=[0, 3, 4])
            if kind == 'perf':
                body = {p: dict(sum_tsc=1000, max_tsc=50, hist=[0, 1, 2]) for p in ('pre', 'ext', 'lease_wait', 'linux', 'post')}
                if m.get('perf_zero_post'): body['post'] = dict(sum_tsc=0, max_tsc=0, hist=[0])
                return dict(operation='snapshot', kind='perf', flags=1 if self.perf_on else 0, entries=dict(syscall=10, fault=1, other=0), **body)
            if kind in ('tasks', 'census'):
                return dict(operation='snapshot', kind=kind)
        if op == 'halt':
            if m.get('halt_busy_spawn_missing') and getattr(self, 'seen_missing', False):
                return {'operation': 'halt', 'errno': 16, 'error': 'Device busy'}, 1
            self.state = 4
            self.events = [{'event': 'core_sync', 'result': 0}, {'event': 'core_mount_cleanup', 'target': '/mnt', 'initial_result': 0, 'flags': 0, 'result': 0},
                           {'event': 'core_mount_cleanup', 'target': '/', 'initial_result': 0, 'flags': 0, 'result': m.get('root_unmount', 0)},
                           {'event': 'core_halt', 'result': 0, 'teardown': 0, 'linux_halted': 0}]
            return {'operation': 'halt'}
        if op == 'reset': self.state = 1; return {'operation': 'reset'}
        if op == 'test-fault':
            self.faults_seen = getattr(self, 'faults_seen', 0) + 1
            # The first BUG belongs to the earlier live-DEAD drain, not the
            # independent fault-case sequence under test.
            self.state = 2 if self.faults_seen > 1 and argv[1] in m.get('fault_not_dead', ()) else 5
            return {'operation': 'test-fault'}
        raise AssertionError('unmodelled lklctl op ' + op)

    def run(self, cmd):
        out = ''; status = 0
        if '/lklctl' in cmd.split(' ')[0] if cmd.startswith('/') else False:
            argv = shlex.split(cmd)[1:]
            r = self.lklctl(argv)
            if isinstance(r, tuple): r, status = r
            out = json.dumps(r) + '\n'
        elif cmd.startswith("grep -a '\"event\"'"):
            path = shlex.split(cmd)[3]
            out = ''.join(json.dumps(e) + '\n' for e in self.ring.get(path, []))
        elif 'sha256 -q' in cmd and 'canonical.sha256' in cmd and 'cat' in cmd:
            out = k1.QUALIFICATION_ROOT_SHA256 + '\n'
        elif cmd.startswith('gzip -c') and 'b64encode' in cmd:      # the driver fetches the scratch image and fscks it on the workstation
            import base64, gzip
            out = base64.encodebytes(gzip.compress(b'BAD' if self.mutate.get('fsck_bad') else b'GOOD')).decode()
        elif cmd.startswith('sysctl -n kern.boottime'):
            out = '{ sec = 1 }\n'
        elif cmd.startswith('procstat -kka'):
            out = ''
        return out, status


def make_runner(guest, log):
    def fake_run(command, *a, **kw):
        if len(command) > 1 and str(command[1]).endswith('kvm-kmod.py'):
            action = command[2]; log.append(action)
            record = dict(command=action, exit_status=0, timed_out=False, panic_detected=False, stdout='', stderr='')
            if action == 'run':
                guest_timeout = int(command[command.index('--timeout') + 1])
                check(kw.get('timeout') == guest_timeout + k1.RUN_RECOVERY_BUDGET_SECONDS,
                      'outer K1 deadline preserves VM panic recovery budget')
                cmd = command[command.index('--') + 1]
                record['stdout'], record['exit_status'] = guest.run(cmd)
                log.append(cmd)
            return subprocess.CompletedProcess(command, 0, stdout=json.dumps(record) + '\n', stderr='')
        return real_run(command, *a, **kw)
    return fake_run


def drive(mutate=None, extra=(), cycles=1, debug=True):
    guest = Guest(mutate); log = []
    # a synthetic blob + bundle in a temp area inside the repo (the driver requires repo-relative paths)
    work = ROOT / 'build/core-k1-driver-host'
    (work / 'bundle/core').mkdir(parents=True, exist_ok=True)
    data = bytearray(64); data[:8] = (0x0045524F434C4B4C).to_bytes(8, 'little')
    data[16] = 0 if '--production' in extra else 1
    (work / 'lkl-core.bin').write_bytes(bytes(data))
    (work / 'bundle/core/hdr.h').write_text('x\n')
    manifest = dict(blob_sha256=hashlib.sha256(bytes(data)).hexdigest(), files={'core/hdr.h': hashlib.sha256(b'x\n').hexdigest()})
    (work / 'bundle/manifest.json').write_text(json.dumps(manifest))
    out = Path(tempfile.mkdtemp()) / 'ledger.jsonl'
    argv = ['core-k1.py', '--slot', '4', '--cycles', str(cycles), '--blob', str(work / 'lkl-core.bin'),
            '--root-sha256', k1.QUALIFICATION_ROOT_SHA256, '--output', str(out), *extra]
    if debug:
        argv.append('--debug')
    subprocess.run = make_runner(guest, log)
    sys.argv = argv
    import contextlib, io
    try:
        with contextlib.redirect_stdout(io.StringIO()):
            rc = k1.main()
    finally:
        subprocess.run = real_run
    rows = [json.loads(l) for l in out.read_text().splitlines()]
    return rc, rows, guest


rc, rows, g = drive()
summary = [r for r in rows if r.get('kind') == 'summary'][-1]
check(rc == 0, f'baseline run passes (rc={rc}, failure={summary.get("failure")})')
check(summary['completed'][1:5] == ['live-halt', 'live-dead-drain', 'snapshots', 'spawn-missing'], 'live cases ran in order: %s' % summary['completed'])
check(summary['qualified'] is False, 'debug run is never qualified')
assertions = {r['step']: r['ok'] for r in rows if r.get('kind') == 'assertion'}
fetches = [r for r in rows if r.get('kind') == 'command' and r['step'].endswith('-fetch-scratch')]
check(fetches and all(isinstance(r['stdout'], dict) and r['stdout']['payload_bytes'] > 0 and r['guest']['exit_status'] == 0 and
                      isinstance(r['guest']['stdout'], dict) and len(json.dumps(r)) < 4000 for r in fetches),
      'fetch-scratch ledger records keep size/sha256/exit status, never the image payload')
for step in ('cycle-0-irq-lease-clean', 'live-halt-irq-lease-clean', 'live-dead-irq-lease-clean',
             'snapshots-irq-lease-clean', 'spawn-missing-irq-lease-clean',
             'live-halt-event-core_halt', 'snapshots-perf-phases-nonzero', 'snapshots-utime-about-100-ticks-per-second', 'spawn-missing-enoent',
             'live-dead-unload-no-malloc-leak', 'live-halt-lease-knob-off', 'snapshots-lease-armed'):
    check(assertions.get(step) is True, 'assertion ran and passed: ' + step)

rc, rows, g = drive(extra=['--skip-live'])
summary = [r for r in rows if r.get('kind') == 'summary'][-1]
check(rc == 0 and 'live-halt' not in summary['completed'], '--skip-live skips the cases')

for name, mutation, expect in (
        ('utime too low', dict(ticks=3), 'snapshots-utime-about-100-ticks-per-second'),
        ('perf phase zero', dict(perf_zero_post=True), 'snapshots-perf-phases-nonzero'),
        ('root unmount failed', dict(root_unmount=-5), 'live-halt-event-core_mount_cleanup'),
        ('missing spawn creates endpoint', dict(spawn_creates=True), 'spawn-missing-proc_endpoints_created-unchanged'),
        ('missing spawn returns a pid', dict(spawn_pid=True), 'spawn-missing-enoent'),
        ('lease never held', dict(no_holds=True), 'live-halt-lease-knob-off'),
        ('foreign IRQ lease owner', dict(irq_lease_violations=1), 'cycle-0-irq-lease-clean'),
        ('scratch image corrupt after HALT', dict(fsck_bad=True), 'cycle-0-e2fsck-scratch')):
    rc, rows, g = drive(mutation)
    summary = [r for r in rows if r.get('kind') == 'summary'][-1]
    check(rc != 0 and summary.get('failure') == expect, f'mutation "{name}" fails exactly {expect} (rc={rc}, failure={summary.get("failure")})')

# a failed live case does not stop the others or the fault cases
rc, rows, g = drive(dict(ticks=3))
summary = [r for r in rows if r.get('kind') == 'summary'][-1]
check(rc != 0 and summary['failure'] == 'snapshots-utime-about-100-ticks-per-second', 'case failure is the reported failure')
check('spawn-missing' in summary['completed'] and 'fault-gp' in summary['completed'] and 'snapshots' not in summary['completed'],
      'later cases and the fault cases still ran: %s' % summary['completed'])
check(not any(r.get('step') == 'snapshots-case-failed' and r.get('ok') for r in rows) and any(r.get('step') == 'snapshots-case-failed' for r in rows), 'case-failed record emitted')

# An isolated ENOENT SPAWN/HALT diagnosis records the failing core, threads and ring
# before the first recovery HALT can consume the evidence.
rc, rows, g = drive(dict(halt_busy_spawn_missing=True), extra=['--only-case', 'spawn-missing'])
summary = [r for r in rows if r.get('kind') == 'summary'][-1]
steps = [r.get('step') for r in rows]
failure = steps.index('spawn-missing-case-failed')
recovery = steps.index('spawn-missing-recover-halt')
check(rc == 1 and summary['failure'] == 'spawn-missing-halt' and not summary['qualified']
      and summary['not_executed'] == ['spawn-missing'],
      'isolated failed SPAWN/HALT preserves original failure and skips other cases')
check(all(failure < steps.index('spawn-missing-failure-' + suffix) < recovery
          for suffix in ('snapshot-core', 'snapshot-tasks', 'snapshot-census', 'procstat', 'ring')),
      'all failing-state diagnostics precede recovery HALT')

# Multiple failed fault assertions retain the first failure, try recovery,
# execute the remaining variants and never qualify the ledger.
rc, rows, g = drive(dict(fault_not_dead=('bug', 'null')), cycles=20, debug=False)
summary = [r for r in rows if r.get('kind') == 'summary'][-1]
fault_failures = [r for r in rows if r.get('kind') == 'assertion' and r['step'].endswith('-case-failed')]
check(rc == 1 and summary['exit_status'] == 1 and not summary['qualified'] and
      summary['failure'] == 'fault-bug-dead-unexpected-state', 'first fault failure persists in unqualified summary')
check([r['step'] for r in fault_failures] == ['fault-bug-case-failed', 'fault-null-case-failed'] and
      'fault-gp' in summary['completed'] and 'fault-bug' in summary['not_executed'] and
      'fault-null' in summary['not_executed'],
      'later fault variants run after two failures: %s' % summary['completed'])
check(any(r.get('step') == 'fault-bug-recover-reset' for r in rows) and
      any(r.get('step') == 'fault-null-recover-reset' for r in rows),
      'failed fault variants reset before the next BOOT')

rc, rows, g = drive(cycles=20, debug=False)
summary = [r for r in rows if r.get('kind') == 'summary'][-1]
check(rc == 0 and summary['qualified'] and summary['exit_status'] == 0 and
      summary['completed'] == [f'cycle-{n}' for n in range(20)] +
      ['live-halt', 'live-dead-drain', 'snapshots', 'spawn-missing',
       'fault-bug', 'fault-null', 'fault-gp'] and not summary['not_executed'],
      'test-blob K1 qualification requires all cycles, live cases and fault cases')

# Production does not invoke the test-only operations. Its Linux shell reads the
# mounted Ubuntu root and writes a scratch proof; WAIT must report exit status 0.
rc, rows, g = drive(extra=['--production'])
summary = [r for r in rows if r.get('kind') == 'summary'][-1]
assertions = {r['step']: r['ok'] for r in rows if r.get('kind') == 'assertion'}
check(rc == 0 and summary['exit_status'] == 0 and summary['failure'] is None and
      summary['completed'] == ['cycle-0'], 'production BOOT/VFS/HALT/RESET/unload cycle passes')
check(assertions.get('cycle-0-spawned') is True and assertions.get('cycle-0-vfs-proof') is True,
      'production VFS proof requires successful Linux SPAWN and WAIT')
check(summary['blob_sha'] == next(r['blob_sha256'] for r in rows if r.get('kind') == 'command') and
      summary['qualified'] is False, 'production debug summary preserves blob SHA and does not qualify')
check(not any(op in g.ops for op in ('test-vfs', 'test-stack', 'test-fault')),
      'production never invokes test-only ops')
rc, rows, g = drive(dict(wait_status=3), extra=['--production'])
summary = [r for r in rows if r.get('kind') == 'summary'][-1]
check(rc == 1 and summary['exit_status'] == 1 and summary['failure'] == 'cycle-0-vfs-proof',
      'production rejects nonzero Linux WAIT status')
rc, rows, g = drive(extra=['--production'], cycles=20, debug=False)
summary = [r for r in rows if r.get('kind') == 'summary'][-1]
check(rc == 0 and summary['qualified'] is True and summary['exit_status'] == 0 and
      summary['completed'] == [f'cycle-{n}' for n in range(20)] and not summary['not_executed'],
      '20 production BOOT/VFS/HALT/RESET cycles qualify without test-only cases')
rc, rows, g = drive(extra=['--production', '--tier', '14m', '--memguard'])
summary = [r for r in rows if r.get('kind') == 'summary'][-1]
check(rc == 0 and summary['tier'] == '14m' and
      any(r.get('step') == 'memguard-on' and r.get('exit_status') == 0 for r in rows),
      'sealed 14m tier accepts production with the memguard gate')
print('core_k1_driver_host: %d failures' % failures)
sys.exit(1 if failures else 0)
