#!/usr/bin/env python3
"""Host test of scripts/core-k5.py's VM bring-up: every gate asks `up` for the SAME hostfwd, so any order of gates on one slot is
accepted by the harness (it refuses `up` on a running slot whose forwards differ: "slot already running with different forwards")."""
import importlib.util, sys, tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
spec = importlib.util.spec_from_file_location('k5', ROOT / 'scripts/core-k5.py')
k5 = importlib.util.module_from_spec(spec)
spec.loader.exec_module(k5)
common = k5.common
fails = 0


def check(c, what):
    global fails
    if not c:
        fails += 1
        print('FAIL', what)


# --- option parsing helpers -----------------------------------------------------------------------------------------------------
check(k5.slot_of(['--slot', '2', '--tier', '14']) == 2, '--slot N')
check(k5.slot_of(['--tier', '14', '--slot=5']) == 5, '--slot=N')
check(k5.slot_of(['--tier', '14']) == 1, 'default slot 1')
check(k5.up_args_for(2) == ('--forward', f'2322:{k5.GUEST_SSH_FORWARD}'), 'slot 2 forward: %s' % (k5.up_args_for(2),))
check(k5.up_args_for(1)[1].startswith('2312:'), 'slot 1 forward port 2312')

# --- main(): the Qualification of every gate carries the identical up_args ----------------------------------------------------------
captured = {}


def fake_execute(self, callback):
    captured['q'] = self
    return 0


real = (common.Qualification.execute, k5.NetworkQualification.execute)
common.Qualification.execute = fake_execute
k5.NetworkQualification.execute = fake_execute
try:
    seen = {}
    for gate in k5.GATES:
        for slot in (1, 2):
            sys.argv = ['core-k5.py', gate, '--slot', str(slot), '--tier', '14']
            check(k5.main() == 0, f'{gate} main runs')
            seen[(gate, slot)] = tuple(captured['q'].up_args)
    for slot in (1, 2):
        forwards = {seen[(gate, slot)] for gate in k5.GATES}
        check(len(forwards) == 1, f'slot {slot}: all gates use the same up args: {forwards}')
        check(forwards == {k5.up_args_for(slot)}, f'slot {slot}: the forward is the K5 ssh forward')
    check(seen[('rfb', 1)] != seen[('rfb', 2)], 'different slots use different host ports')
finally:
    common.Qualification.execute, k5.NetworkQualification.execute = real


# --- the setup() of BOTH Qualification classes passes up_args to the harness `up` ---------------------------------------------------
class Stop(Exception):
    pass


def first_up(q):
    calls = []

    def invoke(step, action, *extra, **kw):
        calls.append((step, action, extra))
        if step == 'vm-up':
            raise Stop()
        return None

    q.invoke = invoke
    q.check = lambda *a, **k: None
    q.emit = lambda *a, **k: None
    try:
        q.setup()
    except Stop:
        pass
    return calls


with tempfile.TemporaryDirectory() as d:
    root = Path(d)
    (root / 'core/include').mkdir(parents=True)
    (root / 'core/include/lkl_core_abi.h').write_text('LKL_BOOT_F_MOUNT_ROOT\n')
    saved_root = common.ROOT, k5.ROOT
    common.ROOT = k5.ROOT = root
    try:
        up = k5.up_args_for(2)
        # generic gates (tty-pty / socket / rfb) in core-k2.Qualification.setup
        q = common.Qualification('k5')
        q.args = type('A', (), dict(tier='14'))()
        q.relative_bundle = Path('.')
        q.build_fixtures = lambda: Path('payload')
        q.up_args = up
        calls = first_up(q)
        check(calls and calls[-1][0] == 'vm-up' and calls[-1][1] == 'up' and calls[-1][2][:3] == ('--tier', '14', up[0]) and up[1] in calls[-1][2],
              'generic setup: vm-up carries --forward: %s' % (calls[-1:],))
        q2 = common.Qualification('k5')                       # no up_args (K2/K3/K4): the command is unchanged
        q2.args = type('A', (), dict(tier='11'))()
        q2.relative_bundle = Path('.')
        q2.build_fixtures = lambda: Path('payload')
        calls = first_up(q2)
        check(calls[-1][2] == ('--tier', '11', '--timeout', '300'), 'K2/K3/K4 setup unchanged: %s' % (calls[-1:],))
        # network-package
        n = k5.NetworkQualification('k5')
        n.args = type('A', (), dict(tier='14', ssh_port=2322))()
        n.relative_bundle = Path('.')
        n.extra = {}
        n.up_args = up
        calls = first_up(n)
        check(calls and calls[-1][0] == 'vm-up' and calls[-1][2] == ('--tier', '14', *up, '--timeout', '300'), 'network setup: vm-up %s' % (calls[-1:],))
    finally:
        common.ROOT, k5.ROOT = saved_root


# A real setup() reaches BOOT with the watchdog only for a test blob, in both
# fixture and Ubuntu-network K5 profiles; native build follows that same bit.
with tempfile.TemporaryDirectory() as d:
    root = Path(d)
    (root / 'core/include').mkdir(parents=True)
    (root / 'core/include/lkl_core_abi.h').write_text('LKL_BOOT_F_MOUNT_ROOT\n')
    saved_root = common.ROOT, k5.ROOT
    common.ROOT = k5.ROOT = root
    try:
        for klass in (common.Qualification, k5.NetworkQualification):
            for test_bit in (0, 1):
                q = klass('k5')
                q.core_test = test_bit
                q.args = type('A', (), dict(tier='14', root_image='/root.ext4', root_sha256='0'*64,
                                            ram_mib=512, cmdline='loglevel=7', init='/mnt/fixtures/kmod_init-linux'))()
                q.relative_bundle = Path('.')
                q.relative_blob = Path('blob')
                q.work = '/scratch'
                q.ctl_path = '/ctl'
                q.up_args = ()
                q.extra = {}
                q.build_fixtures = lambda: Path('payload')
                q.invoke = lambda *a, **kw: None
                q.check = lambda *a, **kw: None
                calls = []
                def run(step, command, *a, **kw):
                    calls.append((step, command))
                    return {'stdout': '0\n0\n0\n0\n' if step == 'boot-controller-credentials' else ''}
                q.run = run
                boots = []
                def control(step, *argv, **kw):
                    if step == 'boot':
                        boots.append(argv)
                        raise Stop()
                    return []
                q.control = control
                try:
                    q.setup()
                except Stop:
                    pass
                check(len(boots) == 1 and ('--lease-watchdog-ms' in boots[0]) == bool(test_bit),
                      '%s test bit %s boot watchdog' % (klass.__name__, test_bit))
                if test_bit:
                    check(boots[0][boots[0].index('--lease-watchdog-ms') + 1] == '1500',
                          '%s test bit watchdog threshold' % klass.__name__)
                native = next(command for step, command in calls if step == 'build-native')
                check(f'make LKL_CORE_TEST={test_bit}' in native, '%s matching native build' % klass.__name__)
    finally:
        common.ROOT, k5.ROOT = saved_root

trip = '{"event":"core_lease_trip","threshold_ms":1500,"owner":77,"pc":222,"comm":"apt"}'
check(common.lease_trip_events('prefix ' + trip + '\n')[0]['comm'] == 'apt',
      'ring event preserves holder, PC and comm even with console prefix')
check(common.lease_trip_events('{"event":"core_halt","result":0}\n') == [], 'non-trip ring event ignored')
check("'lease-watchdog-after-halt'" in (ROOT / 'scripts/core-k2.py').read_text(),
      'K5 drains ring after HALT and before unloading a test blob')
# Simulated cleanup: a watchdog trip emitted DURING HALT is banked and fails
# a formerly passing K5 row; a production row never requests the extra drain.
import contextlib, hashlib, io, json
with tempfile.TemporaryDirectory() as d:
    saved_root = common.ROOT
    common.ROOT = Path(d)
    try:
        for test_bit in (0, 1):
            pair = common.ROOT / f'pair-{test_bit}'
            (pair / 'bundle').mkdir(parents=True)
            blob = pair / 'lkl-core.bin'
            blob.write_bytes(0x0045524F434C4B4C.to_bytes(8, 'little') +
                             bytes(8) + test_bit.to_bytes(4, 'little') + bytes(4))
            digest = hashlib.sha256(blob.read_bytes()).hexdigest()
            (pair / 'bundle/manifest.json').write_text(json.dumps(dict(blob_sha256=digest, files={})))
            q = common.Qualification('k5')
            def setup():
                q.loaded = True
            q.setup = setup
            seen = []
            def run(step, command, *a, **kw):
                seen.append(step)
                return {'exit_status': 0, 'stdout': trip + '\n' if step == 'lease-watchdog-after-halt' else ''}
            q.run = run
            output = common.ROOT / f'row-{test_bit}.jsonl'
            saved_argv = sys.argv
            sys.argv = ['core-k5.py', '--blob', str(blob), '--output', str(output)]
            try:
                with contextlib.redirect_stdout(io.StringIO()):
                    status = q.execute(lambda _: None)
            finally:
                sys.argv = saved_argv
            records = [json.loads(line) for line in output.read_text().splitlines()]
            diagnostic = [row for row in records if row.get('step') == 'lease-watchdog-trips']
            check(('lease-watchdog-after-halt' in seen) == bool(test_bit),
                  'test-only ring drain after HALT (bit %d)' % test_bit)
            check((status, diagnostic[-1]['events'][0]['pc']) == (1, 222) if test_bit else
                  (status == 0 and not diagnostic), 'K5 cleanup trip verdict (bit %d)' % test_bit)
    finally:
        common.ROOT = saved_root


# --- the failed-HALT capture (banked before unload/reset) --------------------------------------------------------------------------------
import subprocess, shlex
cmd = common.halt_failure_capture_command('/home/builder/lkl-kernel/tools/lklctl/lklctl')
check(subprocess.run(['sh', '-n'], input=cmd, text=True, capture_output=True).returncode == 0, 'halt failure capture is valid sh')
for part in ('"logs"', '"snapshot core"', '"snapshot core --threads"', '"snapshot lease"', '"status"', '"state"', '"snapshot tasks"', '"snapshot census"', 'procstat -kka', 'DIAG_CAPTURE', 'timeout -s KILL 8', '/home/builder/lkl-kernel/tools/lklctl/lklctl'):
    check(part in cmd, 'halt failure capture contains %s' % part)
check(cmd.index('"snapshot core"') < cmd.index('"logs"'), 'snapshot core runs before logs (it dumps the per-thread wait channels into the ring)')
check('cut -c' not in cmd, 'the failed-gate capture has NO per-line character cut (the census is one long JSON line: a cut hides the lock holder)')
check('head -c 4000000' in cmd, 'every part is bounded by BYTES, not by line length')
check(cmd.rstrip().endswith('true'), 'halt failure capture never fails the cleanup (ends in true)')
with tempfile.TemporaryDirectory() as d:                         # run it against a fake ctl that prints a recognisable line and exits 1
    fake = Path(d) / 'ctl'
    fake.write_text('#!/bin/sh\necho "FAKE $*"\nexit 1\n')
    fake.chmod(0o755)
    r = subprocess.run(['sh', '-c', common.halt_failure_capture_command(str(fake))], capture_output=True, text=True)
    check(r.returncode == 0 and 'FAKE logs' in r.stdout and 'FAKE snapshot core' in r.stdout and 'FAKE snapshot census' in r.stdout and 'DIAG_CAPTURE procstat' in r.stdout,
          'halt failure capture runs every part even when ctl fails: rc=%s %r' % (r.returncode, r.stdout[:200]))
src = (ROOT / 'scripts/core-k2.py').read_text()
check(src.count('halt_failure_capture_command(self.ctl_path)') == 2 and "'failure-capture-before-halt'" in src and
      src.index("'failure-capture-before-halt'") < src.index("'cleanup-halt'"), 'the capture runs before HALT on a failed gate AND after a failed HALT')
check("init_arguments.append('--core-dumps')" in src and
      "self.args.init == '/mnt/fixtures/kmod_init-linux'" in src,
      'K5 fixture rows enable writable-disk core dumps at PID 1 boot')
check("self.crash_capture_hook(console)" in src and
      src.index('self.crash_capture_hook(console)') < src.index("unload = self.run('cleanup-unload'"),
      'K5 failure core evidence copied before unload')
k5_src = (ROOT / 'scripts/core-k5.py').read_text()
check(k5_src.count('q.crash_capture_hook = lambda console: capture_fixture_crash(q, console)') == 2 and
      "LKL_CORE_CAPTURE_DIR=str(q.args.output.parent / 'crash-capture')" in k5_src,
      'K5 RFB, fixture, and Ubuntu-network rows wire up core capture')
# A failed fixture row copies its private ext4 image and extracts binary core
# bytes before cleanup removes that image; SSH is simulated, debugfs is real.
import shutil
from types import SimpleNamespace
from unittest.mock import patch
import vm_key
with tempfile.TemporaryDirectory() as d:
    root = Path(d)
    contents = root / 'contents/crash'
    contents.mkdir(parents=True)
    expected_core = b'K5-LINUX-CORE\x00\xff'
    (contents / 'core.fixture.7.8').write_bytes(expected_core)
    image = root / 'fixture.ext4'
    with image.open('wb') as output:
        output.truncate(8 * 1024 * 1024)
    built = subprocess.run(['mke2fs', '-q', '-t', 'ext4', '-F', '-d', str(root / 'contents'), str(image)],
                           capture_output=True, text=True)
    check(built.returncode == 0, 'synthetic crash fixture disk built')
    rows = []
    q = SimpleNamespace(args=SimpleNamespace(output=root / 'row.jsonl', slot=3, host='kvmhost'),
                        work='/home/builder/lkl-kernel/build/test', emit=rows.append)
    original_run = subprocess.run
    def fake_ssh(command, **kwargs):
        if command[0] == 'ssh':
            with image.open('rb') as stream:
                shutil.copyfileobj(stream, kwargs['stdout'])
            return subprocess.CompletedProcess(command, 0, b'', b'')
        return original_run(command, **kwargs)
    with patch.object(k5.subprocess, 'run', side_effect=fake_ssh), \
         patch.object(vm_key, 'resolve_ssh_key', return_value=root / 'test-key'):
        k5.capture_fixture_crash(q, '[6.0] fixture: segfault at 0 ip 1234 sp 5678 error 4')
    record = rows[-1]
    check(record['passed'] and record['image_copy_exit_status'] == 0 and record['extract_exit_status'] == 0,
          'fixture image copied and extracted: %s' % record)
    check(any(Path(item['path']).read_bytes() == expected_core for item in record['core_files']),
          'binary core preserved in row evidence')
    check((root / 'linux-crash-capture/dmesg-segfault.log').read_text().strip().endswith('error 4'),
          'Linux segfault dmesg line preserved')
print('core_k5_driver_host: %d failures' % fails)
sys.exit(1 if fails else 0)
