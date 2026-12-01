#!/usr/bin/env python3
"""Host-only unit regression of native K6 command/evidence contracts; not a VM qualification receipt."""
import importlib.util, json, shlex, sys, tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
spec = importlib.util.spec_from_file_location('k6', ROOT / 'scripts/core-k6.py')
k6 = importlib.util.module_from_spec(spec); spec.loader.exec_module(k6)
fails = 0
def check(c, what):
    global fails
    if not c:
        fails += 1; print('FAIL', what)

cmd = shlex.split(k6.boot_command('/ctl', '/w.ext4', '/s.img', 512, 2223, 5901))
check(cmd[:2] == ['/ctl', 'boot'], 'verb')
check(cmd[cmd.index('--cmdline') + 1] == 'loglevel=7 ds=nocloud;s=file:///var/lib/cloud/seed/nocloud/', 'cmdline')
check(not any('console=' in t for t in cmd), 'no console=')
check(cmd.count('--forward') == 2 and 'tcp:2223:22' in cmd and 'tcp:5901:5900' in cmd, 'forwards')
check(cmd[cmd.index('--init') + 1] == '/sbin/init' and cmd.count('--init-env') == 3, 'init')
check(cmd.index('--disk-rw') < cmd.index('--disk-ro'), 'root disk first')
check(cmd[cmd.index('--disk-swap') - 2:cmd.index('--disk-swap')] == ['--disk-rw', '/w.ext4.swap'], 'native swap is a separate writable disk')
check(cmd.index('--disk-ro') < cmd.index('--disk-swap'), 'swap follows the seed to preserve disk indices')
check('1:vfat:/var/lib/cloud/seed/nocloud:ro,nosuid,nodev,noexec,mkdir' in cmd, 'seed mount')
check('--lease-watchdog-ms' not in cmd, 'production boot leaves watchdog off')
test_cmd = shlex.split(k6.boot_command('/ctl', '/w.ext4', '/s.img', 512, 2223, lease_watchdog_ms=1500))
check(test_cmd[test_cmd.index('--lease-watchdog-ms') + 1] == '1500', 'test boot arms 1.5 s watchdog')
check('tcp:2223:22:127.0.0.1' in shlex.split(k6.boot_command('/c', 'w', 's', 512, 2223, bind='127.0.0.1')), 'bind')
try: k6.kernel_cmdline('console=ttyLKL0'); check(False, 'console rejected')
except ValueError: pass
check(k6.DEFAULT_MEMORY_MIB == 6144 and k6.SLOT_VM_RAM_MIB == 8192 and k6.SWAP_BYTES == 8 << 30, 'PS5 memory profile')
check(k6.MAX_MEMORY_MIB == 7680 and k6.SLOT_VM_RAM_MIB - k6.MAX_MEMORY_MIB == k6.HOST_HEADROOM_MIB >= 512, 'memory cap is the slot VM minus a >= 512 MiB margin')
for ok_mib in (64, 2048, 3072, 6144, 7680):
    check(shlex.split(k6.boot_command('/c', 'w', 's', ok_mib, 1))[shlex.split(k6.boot_command('/c', 'w', 's', ok_mib, 1)).index('--ram-mib') + 1] == str(ok_mib), 'memory accepted %d' % ok_mib)
for bad_mib in (0, 63, 7681, 8192):
    try: k6.boot_command('/c', 'w', 's', bad_mib, 1); check(False, 'memory refused %d' % bad_mib)
    except ValueError: check(True, 'memory refused %d' % bad_mib)
try: k6.boot_command('/c', 'w', 's', 8, 1); check(False, 'memory range')
except ValueError: pass

def log(drop=False, sha=k6.IMAGE_SHA256, live=0):
    L = [f'SOURCE_SHA256_BEFORE={k6.IMAGE_SHA256}', f'SOURCE_SHA256_AFTER={sha}', 'RUNTIME_STATUS=0',
         'SOURCE_IMAGE_UNCHANGED=true', 'DISPOSABLE_IMAGES_REMOVED=true', 'ORDERLY_POWEROFF=pid1-exited',
         'RESET_STATUS=0 UNLOAD_STATUS=0 HALT_STATUS=0', '[    0.1] some kernel line']
    L.append('{"event":"core_sync","result":0}')
    L.append('{"event":"core_mount_cleanup","target":"/var/lib/cloud/seed/nocloud","initial_result":0,"flags":0,"result":0}')
    if not drop:
        L.append('{"event":"core_mount_cleanup","target":"/","initial_result":-16,"flags":2,"result":0}')
    L += ['{"event":"core_net_stats","created":5,"accepted":2,"closed":5,"sent_bytes":1,"received_bytes":2,"readiness_wakeups":9,"calls":40,"errors":0,"sockets_live_at_halt":%d}' % live,
          '{"event":"core_halt","result":0,"teardown":0,"linux_halted":1}']
    return '\n'.join(L) + '\n'
with tempfile.TemporaryDirectory() as d:
    p = Path(d) / 'l'
    p.write_text(log()); check(k6.judge(p)['passed'], 'judge accepts core events')
    p.write_text(log().replace('ORDERLY_POWEROFF=pid1-exited', 'ORDERLY_POWEROFF=requested')); check(not k6.judge(p)['passed'], 'judge rejects a forced (not orderly) stop')
    p.write_text(log().replace('"linux_halted":1', '"linux_halted":0')); check(not k6.judge(p)['passed'], 'judge rejects linux_halted 0')
    p.write_text(log().replace('"result":0}\n{"event":"core_net', '"result":-5}\n{"event":"core_net', 1)); check(not k6.judge(p)['passed'], 'judge rejects failed unmount')
    p.write_text(log(sha='0' * 64)); check(not k6.judge(p)['passed'], 'judge rejects changed source')
    p.write_text(log(drop=True)); check(not k6.judge(p)['passed'], 'missing root unmount is not cleanup proof')
    p.write_text(log(live=1)); check(k6.judge(p)['passed'], 'pre-fini socket observation is not a post-teardown leak')
    p.write_text(log().replace('UNLOAD_STATUS=0', 'UNLOAD_STATUS=not-run'))
    check(not k6.judge(p)['passed'], 'unexecuted cleanup is not status zero')
    p.write_text(log().replace('"result":0,"teardown":0', '"result":false,"teardown":0'))
    check(not k6.judge(p)['passed'], 'boolean false is not an integer status')
    trip = {'event': 'core_lease_trip', 'threshold_ms': 1500, 'owner': 77, 'pc': 123456, 'comm': 'apt'}
    p.write_text(log() + json.dumps(trip) + '\n')
    verdict = k6.judge(p)
    check(not verdict['passed'] and verdict['evidence']['lease_trips'] == [trip],
          'a trip during HALT fails the row and banks owner, PC and comm')
t = k6.tunnel_command(4)
check(t[t.index('-p') + 1] == '2340' and '127.0.0.1:2223:127.0.0.1:2223' in t and 'ProxyCommand=ssh kvmhost -W %h:%p' in t, 'tunnel')
names, steps = k6.plan(type('A', (), dict(slot=2, run_id='x', tier='14', blob=Path('b'), seed_local=None, seed_guest='/home/builder/lkl-inputs/cidata.img', memory_mib=512,
    runtime_port=2223, vnc_port=None, bind='0.0.0.0', init_timeout=1200, poweroff_wait=240))())
check([x[0] for x in steps] == ['up', 'stage-inputs', 'sync', 'install-frozen-abi', 'build-native', 'run-pid1', 'post-cleanup'], 'plan steps')
up = steps[0][1]
check(up[up.index('--mem-mib') + 1] == '8192', 'FreeBSD slot memory')
swap = k6.swap_image(names['work'])
check(f'truncate -s {8 << 30} {swap}' in steps[5][1][-1] and swap in steps[6][1][-1], 'stage and clean up private swap')
sync = steps[2][1]
check('core/include' not in sync and 'build/core-k6-x/bundle' in sync and 'build/core-k6-x/lkl-core.bin' in sync, 'sync: banked blob+bundle, no core/include')
check('/bundle/. ' in steps[3][1][-1] and '/bundle/core/.' not in steps[3][1][-1],
      'install all frozen controller/helper/assets inputs, not headers alone')
check(names['blob'].endswith('build/core-k6-x/lkl-core.bin') and '/home/builder/lkl-inputs/cidata.img' in steps[5][1][-1] and 'kldunload' in steps[6][1][-1] and steps[6][1][-1].index('kldunload') < steps[6][1][-1].index('rm -f'), 'guest paths + unload-before-delete cleanup')
check('PID1_OWNER_BUSY' in steps[5][1][-1] and names['owner_token'] == 'x', 'run-specific remote ownership')
check('CLEANUP_OWNER_MISMATCH' in steps[6][1][-1] and 'pkill' not in steps[6][1][-1], 'cleanup refuses foreign ownership, never broad-kills controllers')
check('not-run' in steps[5][1][-1], 'unexecuted control statuses are not invented zeroes')
run_script = steps[5][1][-1]
for required in ('BOOT_COMMAND=', 'DIAG_STALL', 'DIAG_CENSUS', 'DIAG_LEASE', 'DIAG_PROCSTAT',
                 'SNAP_core', 'SNAP_tasks', 'SNAP_$k', 'PO t=', ' + 240 '):
    check(required in run_script, 'retained v14 diagnostic: ' + required)
trace_command = shlex.split(k6.boot_command('/ctl', '/w', '/s', 512, 2223, trace=True))
check('--trace' in trace_command and '--net-address' in trace_command, 'native trace opt-in preserves the v14 net address')
test_args = type('A', (), dict(slot=2, run_id='watchdog', tier='14', blob=Path('b'), seed_local=None,
    seed_guest='/s', memory_mib=512, runtime_port=2223, vnc_port=None, bind='0.0.0.0',
    init_timeout=1200, poweroff_wait=240, blob_test=True, exploratory_test_blob=True))()
_, test_steps = k6.plan(test_args)
check('--lease-watchdog-ms 1500' in test_steps[5][1][-1] and
      'make LKL_CORE_TEST=1' in test_steps[4][1][-1],
      'test-blob run script and native build use authenticated test bit')
test_args.blob_test = False
_, prod_steps = k6.plan(test_args)
check('--lease-watchdog-ms' not in prod_steps[5][1][-1] and
      'make LKL_CORE_TEST=1' not in prod_steps[4][1][-1],
      'actual production blob keeps original BOOT and native build even with exploratory option')
import hashlib
with tempfile.TemporaryDirectory() as d:
    saved_root = k6.ROOT
    k6.ROOT = Path(d)
    try:
        for flag in (0, 1):
            source = k6.ROOT / f'source-{flag}'
            (source / 'bundle').mkdir(parents=True)
            blob = source / 'lkl-core.bin'
            blob.write_bytes(0x0045524F434C4B4C.to_bytes(8, 'little') + bytes(8) + flag.to_bytes(4, 'little') + bytes(4))
            (source / 'bundle/manifest.json').write_text(json.dumps(dict(blob_sha256=hashlib.sha256(blob.read_bytes()).hexdigest(), files={})))
            args = type('A', (), dict(blob=blob, run_id=f'watchdog-{flag}', exploratory_test_blob=True))()
            k6.bank(args)
            check(args.blob_test is bool(flag), 'banked and verified blob test flag %d' % flag)
    finally:
        k6.ROOT = saved_root


# ---- execute(): concurrent probes + stop file + qualification -------------------------------------------------------
import argparse, subprocess, threading, time
real_run = subprocess.run


def drive(dead_line=None, probe_passes=True, pid1_log=None, probes=True, banner=True, stop_hangs=False, run_hangs=False, init_timeout=None, run_budget=None, up_sleep=0, probe_blocks=False, guest_exits_early=False, failed_step=None, guest_status=0, guest_timeout=False, trace=False):
    stop = threading.Event()
    seen = dict(probe_started=threading.Event(), stop_requested=False, probe_ran_while_alive=False, forward=False, timeouts={}, harness_stop_calls=0, ssh_stop=None)
    out_dir = Path(tempfile.mkdtemp())

    class R:
        def __init__(self, rc=0, out='', err=''): self.returncode, self.stdout, self.stderr = rc, out, err

    def fake(cmd, **kw):
        if cmd[0] == 'ssh':
            seen.setdefault('ssh_commands', []).append(list(cmd))
        if cmd[0] == 'ssh' and f"touch {names['stop']}" in cmd[-1]:            # the stop file: DIRECT ssh to the slot VM (never `kvm-kmod.py run`)
            seen['ssh_stop'] = cmd
            seen['timeouts']['stop'] = kw.get('timeout')
            if stop_hangs:
                raise subprocess.TimeoutExpired(cmd, kw.get('timeout'))
            seen['stop_requested'] = True; stop.set(); return R(0, '')
        if cmd[0] == 'ssh':                                   # sshd banner poll through kvmhost
            return R(0, 'SSH-' if banner else '')
        action = cmd[2] if len(cmd) > 2 else ''
        script = cmd[-1]
        if failed_step and failed_step in script:
            raise OSError('simulated host launch failure')
        if action == 'run' and 'lklctl' in script and 'snapshot core' in script:
            seen['timeouts']['run-pid1'] = kw.get('timeout'); seen['timeouts']['run-pid1-guest'] = int(cmd[cmd.index('--timeout') + 1])
        if action == 'run' and f"touch {names['stop']}" in script:
            seen['harness_stop_calls'] += 1
        if action == 'up':
            time.sleep(up_sleep)
            seen['forward'] = '--forward' in cmd and '2322:2223' in cmd
        if action == 'run' and f"touch {names['stop']}" in script:
            raise AssertionError('stop must not reacquire the long-running harness lock')
        if action == 'run' and 'lklctl' in script and 'snapshot core' in script:   # the run-pid1 guest script: blocks until the stop file
            seen['probe_ran_while_alive'] = not stop.is_set()
            if guest_exits_early:
                seen['probe_started'].wait(10)                      # the probe driver is running (blocked) when the guest run ends
                return R(0, json.dumps(dict(exit_status=1, timed_out=False, panic_detected=False, stdout=log() + '\nSTALL_ABORT window=600s min_syscalls=1000 t=700')))
            if run_hangs:
                raise subprocess.TimeoutExpired(cmd, kw.get('timeout'), output=b'partial guest output')
            stop.wait(2 if stop_hangs else 30)
            return R(0, json.dumps(dict(exit_status=guest_status, timed_out=guest_timeout, panic_detected=False, stdout=(pid1_log if pid1_log is not None else log()) + ('\n' + dead_line if dead_line else ''))))
        return R(0, json.dumps(dict(exit_status=0, timed_out=False, panic_detected=False)))

    def probe_fn(args, emit):
        seen['probe_started'].set()
        if probe_blocks:
            time.sleep(30)
        seen['probe_ran_while_alive'] = not stop.is_set()
        emit(dict(kind='probe', name='fake'))
        return dict(passed=probe_passes, records=[dict(name='two-hop', passed=probe_passes)])

    args = argparse.Namespace(slot=2, tier='14', host='kvmhost', blob=Path('b'), seed_local=None, seed_guest='/home/builder/lkl-inputs/cidata.img',
                              memory_mib=512, runtime_port=2223, vnc_port=None, bind='0.0.0.0', init_timeout=(init_timeout or (60 if banner else 6)), poweroff_wait=240, run_id='t', probes=probes,
                              probe_fn=probe_fn, trace=trace, run_budget=run_budget if run_budget is not None else 3600, exploratory_test_blob=False, output=out_dir / 'l.jsonl', blob_sha256='0' * 64)
    names, steps = k6.plan(args)
    subprocess.run = fake
    import contextlib, io
    try:
        with contextlib.redirect_stdout(io.StringIO()):
            rc = k6.execute(args, names, steps)
    finally:
        subprocess.run = real_run
        (ROOT / 'artifacts/t-ring.log').unlink(missing_ok=True)
    rows = [json.loads(l) for l in args.output.read_text().splitlines()]
    return rc, rows, seen


rc, rows, seen = drive()
summary = [r for r in rows if r['kind'] == 'summary'][-1]
check(rc == 0 and summary['qualified'] is True and summary['probes_run'] and summary['probes_passed'], 'all gates pass -> qualified, rc 0 (%s)' % summary)
check(seen['forward'] and seen['stop_requested'] and seen['probe_ran_while_alive'], 'probes ran while the guest run was alive; --forward on up; stop file requested: %s' % seen)
check(any(r.get('kind') == 'probe' for r in rows), 'probe records are in the ledger')
rc, rows, seen = drive(probe_passes=False)
summary = [r for r in rows if r['kind'] == 'summary'][-1]
check(rc == 4 and summary['qualified'] is False and summary['probes_passed'] is False and summary['evidence_passed'], 'failed probes -> not qualified, rc 4')
rc, rows, seen = drive(pid1_log=log(sha='0' * 64))
check(rc == 1 and [r for r in rows if r['kind'] == 'summary'][-1]['qualified'] is False, 'failed native judge -> not qualified even with passing probes')
rc, rows, seen = drive(pid1_log=log() +
                       'STATE_BEFORE_HALT {"state":5}\n'
                       '{"event":"core_lease_trip","threshold_ms":1500,"owner":77,"pc":123456,"comm":"apt"}\n')
trip_summary = next(row for row in rows if row['kind'] == 'summary')
check(rc == 1 and trip_summary['dead_detected'] and
      trip_summary['evidence']['evidence']['lease_trips'][0]['comm'] == 'apt' and
      trip_summary['evidence']['evidence']['lease_trips'][0]['pc'] == 123456 and
      not trip_summary['evidence_passed'],
      'watchdog DEAD during HALT fails K6 and retains holder, PC and comm in row summary')
rc, rows, seen = drive(banner=False)
summary = [r for r in rows if r['kind'] == 'summary'][-1]
check(summary['qualified'] is False and summary['probes_run'] and not summary['probes_passed'], 'no sshd -> probes skipped, not qualified')
check(summary['qualified'] is False, 'no sshd banner -> not qualified')
rc, rows, seen = drive(probes=False)
summary = [r for r in rows if r['kind'] == 'summary'][-1]
check(rc == 3 and summary['qualified'] is False and summary['probes_run'] is False, '--no-probes: never qualified (rc 3)')
rc, rows, seen = drive(guest_status=False)
check(rc == 1 and not [r for r in rows if r['kind'] == 'summary'][-1]['qualified'], 'boolean guest status never passes')
rc, rows, seen = drive(guest_timeout=True)
check(rc == 1 and not [r for r in rows if r['kind'] == 'summary'][-1]['qualified'], 'guest timeout never passes')
rc, rows, seen = drive(failed_step='make clean')
check(rc == 1 and any(r.get('step') == 'post-cleanup' for r in rows), 'host launch failure still performs independent cleanup')
check(all('timeout_seconds' in r and 'guest_timeout_seconds' in r for r in rows if r['kind'] == 'command'), 'exact time budgets recorded')

# ---- timeouts and the stop-file route (VmTiers' K6 failure-path findings) ----------------------------------------------------------
import recovery_budget
rc, rows, seen = drive()
check(seen['harness_stop_calls'] == 0 and seen['ssh_stop'] is not None, 'the stop file goes over a direct ssh, not through the harness `run` (flock): %s' % (seen['ssh_stop'],))
ssh_stop = seen['ssh_stop']
check(ssh_stop[ssh_stop.index('-p') + 1] == '2320' and ssh_stop[-2] == 'root@127.0.0.1' and 'ProxyCommand=ssh' in ' '.join(ssh_stop), 'stop ssh targets the slot VM through kvmhost')
check(any(r.get('kind') == 'stop-file' and r['exit_status'] == 0 for r in rows), 'the stop-file attempt is a ledger record')
stop_record = next(row for row in rows if row.get('kind') == 'stop-file')
check(f"touch {stop_record['path']}" in ssh_stop[-1] and '/token)' in ssh_stop[-1],
      'direct stop authenticates the current owner and touches the exact controller stop path')
rc, rows, seen = drive(trace=True)
check(rc == 0 and seen['stop_requested'] and seen['harness_stop_calls'] == 0,
      'pre-BOOT trace-follower stop is not mistaken for the controller stop path')
guest_to, outer_to = seen['timeouts']['run-pid1-guest'], seen['timeouts']['run-pid1']
check(outer_to >= guest_to + recovery_budget.RUN_RECOVERY_BUDGET_SECONDS, 'run-pid1 outer %s leaves the full recovery budget %s over the guest timeout %s' % (outer_to, recovery_budget.RUN_RECOVERY_BUDGET_SECONDS, guest_to))
check(seen['timeouts']['stop'] is not None and seen['timeouts']['stop'] <= 60, 'the stop call has its own short deadline: %s' % seen['timeouts']['stop'])
rc, rows, seen = drive(stop_hangs=True)
summary = [r for r in rows if r['kind'] == 'summary'][-1]
check(any(r.get('kind') == 'stop-file' and r['timed_out'] is True and r['exit_status'] is None for r in rows), 'a hanging stop call is recorded as timed out (TimeoutExpired never escapes)')
check(summary['steps']['post-cleanup']['ok'] and 'run-pid1' in summary['steps'], 'hanging stop: the run is joined, post-cleanup ran, summary written (rc=%s)' % rc)
rc, rows, seen = drive(run_hangs=True)
summary = [r for r in rows if r['kind'] == 'summary'][-1]
check(summary['qualified'] is False and summary['steps']['run-pid1']['timed_out'] is True and 'post-cleanup' in summary['steps'] and summary['steps']['post-cleanup']['ok'],
      'a run-pid1 that hits its outer deadline: recorded timed out, cleanup still runs, never qualified')
# every other plan step: outer = its own --timeout + the recovery budget
names, steps = k6.plan(type('A', (), dict(slot=2, run_id='x', tier='14', blob=Path('b'), seed_local=None, seed_guest='/s', memory_mib=512, runtime_port=2223,
                                         vnc_port=None, bind='0.0.0.0', init_timeout=1800, poweroff_wait=300, probes=True))())
for name, argv_ in steps:
    if '--timeout' in argv_:
        check(k6.step_outer_timeout(argv_) == int(argv_[argv_.index('--timeout') + 1]) + recovery_budget.RUN_RECOVERY_BUDGET_SECONDS + 60, 'step %s outer timeout' % name)
check(k6.worst_case_run_seconds(type('A', (), dict(run_budget=3600))()) == 3600 and k6.worst_case_run_seconds(type('A', (), {})()) == 900, 'worst_case_run_seconds = the hard run budget')
check(k6.outer_timeout(2280) - 2280 == recovery_budget.RUN_RECOVERY_BUDGET_SECONDS + 60, 'outer_timeout margin')

# ---- shorter runs: default init timeout, run budget, stall abort ------------------------------------------------------------------
import re, shutil, os
check(k6.DEFAULT_INIT_TIMEOUT == 300 and k6.DEFAULT_RUN_BUDGET == 900 and k6.DEFAULT_STALL_TIMEOUT == 120, 'defaults: init 300, run budget 900, stall 120')
default_plan_script = [st for n, st in k6.plan(type('A', (), dict(slot=2, run_id='x', tier='14', blob=Path('b'), seed_local=None, seed_guest='/s', memory_mib=512, runtime_port=2223, vnc_port=None, bind='0.0.0.0', init_timeout=k6.DEFAULT_INIT_TIMEOUT, poweroff_wait=240, probes=True))())[1] if n == 'run-pid1'][0][-1]
check('STALL_ABORT window=120s' in default_plan_script and 'deadline=$(( t_boot + 300 ))' in default_plan_script, 'default guest script: 120 s stall window, 300 s init deadline')
import io, contextlib
with contextlib.redirect_stdout(io.StringIO()):
    k6.main([])
    check(k6.main(['--runs', '1']) == 0, 'matrix single-run driver row is admitted')
with contextlib.redirect_stderr(io.StringIO()):
    try:
        k6.main(['--slot', '1', '--runs', '1'], acceptance=True)
        check(False, 'acceptance must reject a single run')
    except SystemExit as error:
        check(error.code == 2, 'acceptance keeps its two-consecutive-run minimum')
names, steps = k6.plan(type('A', (), dict(slot=2, run_id='x', tier='14', blob=Path('b'), seed_local=None, seed_guest='/s', memory_mib=512, runtime_port=2223,
                                         vnc_port=None, bind='0.0.0.0', init_timeout=k6.DEFAULT_INIT_TIMEOUT, poweroff_wait=240, probes=True, stall_timeout=600, stall_min_syscalls=1000))())
script = [st for n, st in steps if n == 'run-pid1'][0][-1]
check('--init-timeout' in open(ROOT / 'scripts/core-k6.py').read() and 'default=DEFAULT_INIT_TIMEOUT' in open(ROOT / 'scripts/core-k6.py').read(), 'argparse default is the constant')
check('STALL_ABORT window=600s min_syscalls=1000' in script and 'DIAG_RING' in script and 'procstat -kka' in script and 'DIAG_TASKS' in script and 'DIAG_CORE' in script
      and 'if [ "${stalled:-0}" -eq 1 ]; then orderly=stalled-no-poweroff; else' in script, 'guest script: stall abort + diagnostics (core, tasks, procstat, ring) + no poweroff wait on a stall')
check(subprocess.run(['sh', '-n'], input=script, text=True, capture_output=True).returncode == 0, 'guest script is valid sh')
awk = re.search(r'awk (-v now=.*?) "\$status\.samples"', script)
check(awk is not None, 'the stall awk is in the script')
def stalled(samples, now, sc):
    d = Path(tempfile.mkdtemp()); f = d / 'samples'; f.write_text(''.join(f'{t} {c}\n' for t, c in samples))
    r = subprocess.run(['sh', '-c', f'now={now}; sc={sc}; awk ' + awk.group(1) + f' {f}'], capture_output=True, text=True)
    return r.returncode == 0
S = [(1000 + 2 * i, 5 * i) for i in range(500)]                         # 2.5 syscalls/s: below 1000 per 600 s? 1500 per 600 s
check(not stalled(S, 1000 + 2 * 499, 5 * 499), 'a guest making 1500 syscalls in the window is not stalled')
S = [(1000 + 2 * i, 4000 + i) for i in range(400)]                      # 0.5 syscalls/s: 300 per 600 s
check(stalled(S, 1000 + 2 * 399, 4000 + 399), 'a guest making 300 syscalls in the window IS stalled')
S = [(1000 + 2 * i, 4000 + i) for i in range(100)]
check(not stalled(S, 1000 + 2 * 99, 4000 + 99), 'no sample older than the window yet: not stalled (a fresh boot)')
S = [(1000 + 2 * i, 30000 * i) for i in range(200)] + [(1400 + 2 * i, 30000 * 200) for i in range(250)]   # busy then frozen for 500 s
check(not stalled(S, 1400 + 2 * 249, 30000 * 200), 'frozen for 500 s of a 600 s window: not yet')
S = S + [(1900 + 2 * i, 30000 * 200) for i in range(100)]
check(stalled(S, 1900 + 2 * 99, 30000 * 200), 'frozen for 600+ s: stalled (sliding window)')

# budget: an exhausted run budget skips to post-cleanup, fails the run, and is recorded; a smaller budget clamps the outer deadline
k6.CLEANUP_RESERVE_SECONDS = 1
rc, rows, seen = drive(run_budget=2, up_sleep=1.3)
summary = [r for r in rows if r['kind'] == 'summary'][-1]
check(summary['budget_exceeded'] is True and summary['qualified'] is False and summary['steps']['post-cleanup']['ok'] and rc != 0
      and summary['steps']['sync']['ok'] is False if 'sync' in summary['steps'] else True, 'exhausted budget: failed, post-cleanup still ran, budget_exceeded recorded: %s' % {k: v for k, v in summary.items() if k != 'steps'})
check(any(r.get('kind') == 'budget' and r.get('skipped') for r in rows), 'a budget ledger row names the skipped step')
check([n for n, v in summary['steps'].items() if 'skipped' in v] and all(v['timed_out'] for v in summary['steps'].values() if 'skipped' in v), 'the step the budget ran out at is recorded as skipped/timed out: %s' % list(summary['steps']))
rc, rows, seen = drive(run_budget=100)
summary = [r for r in rows if r['kind'] == 'summary'][-1]
check(seen['timeouts']['run-pid1'] <= 100 and seen['timeouts']['run-pid1'] >= 90 and summary['budget_exceeded'] is False and summary['qualified'] is True,
      'a smaller budget clamps the run-pid1 outer deadline (%s) and does not fail a run that fits' % seen['timeouts'])
rc, rows, seen = drive(run_budget=100, run_hangs=True)
summary = [r for r in rows if r['kind'] == 'summary'][-1]
check(summary['budget_exceeded'] is True and summary['qualified'] is False and summary['steps']['post-cleanup']['ok'], 'run-pid1 killed at the clamped deadline: budget_exceeded, cleanup ran')
# the guest ends first (stall abort) while the probe driver is blocked: bounded drain, probes marked aborted, run failed, stall_abort in the summary
k6.PROBE_DRAIN_SECONDS = 1
t0 = time.time()
rc, rows, seen = drive(guest_exits_early=True, probe_blocks=True)
summary = [r for r in rows if r['kind'] == 'summary'][-1]
check(summary['steps']['run-pid1']['guest_exit_status'] == 1 and time.time() - t0 < 20 and 'still running' in str(summary['probes_note']) and summary['stall_abort'] is True and summary['qualified'] is False and summary['probes_passed'] is False and summary['steps']['post-cleanup']['ok'] and rc != 0,
      'stall abort with a blocked probe driver: bounded, failed, stall_abort recorded (%.1fs)' % (time.time() - t0))

# ---- DEAD evidence: STATE_BEFORE_HALT before HALT, summary dead_detected, a late DEAD is never clean ---------------------------------
script = [st for n, st in k6.plan(type('A', (), dict(slot=2, run_id='x', tier='14', blob=Path('b'), seed_local=None, seed_guest='/s', memory_mib=512, runtime_port=2223, vnc_port=None, bind='0.0.0.0', init_timeout=300, poweroff_wait=240, probes=True))())[1] if n == 'run-pid1'][0][-1]
check(script.index('STATE_BEFORE_HALT') < script.index('lklctl halt') and 'DEAD_BEFORE_HALT=1' in script and 'DEAD_RING' in script and 'DEAD_PROCSTAT' in script
      and script.index('DEAD_RING') < script.index('lklctl halt'), 'guest script: STATE_BEFORE_HALT then the DEAD ring/snapshots/procstat, all before HALT')
check(subprocess.run(['sh', '-n'], input=script, text=True, capture_output=True).returncode == 0, 'guest script (DEAD evidence) is valid sh')
rc, rows, seen = drive()
check([r for r in rows if r['kind'] == 'summary'][-1]['dead_detected'] is False, 'clean run: dead_detected false')
for line in ('STATE_BEFORE_HALT {"operation":"state","state":5,"dead_reason":3}', 'DEAD_BEFORE_HALT=1', 'PROGRESS t=90 {"operation":"state","state":5,"dead_reason":3} "vec_syscalls":9'):
    rc, rows, seen = drive(dead_line=line)
    summary = [r for r in rows if r['kind'] == 'summary'][-1]
    check(summary['dead_detected'] is True and summary['qualified'] is False, 'a DEAD record (%s...) -> dead_detected, never qualified' % line[:24])

# ---- remote login-shell safety (FreeBSD 11.x root uses csh) ----
def unprotected(remote):
    """Return csh hazards outside the single-quoted script passed to sh."""
    out, quote, i = [], False, 0
    while i < len(remote):
        c = remote[i]
        if quote:
            quote = c != "'"
        elif c == "'":
            quote = True
        elif c == '\\':
            i += 1
        else:
            out.append(c)
        i += 1
    text = ''.join(out)
    return [t for t in ('$(', '`', '${') if t in text]

check(unprotected('test "$(cat x)" = y && touch z') == ['$('] and unprotected("/bin/sh -c 'test \"$(cat x)\" = y'") == [] and unprotected('echo `id`') == ['`'],
      'the csh-hazard detector itself (positive/negative/backtick)')
rc, rows, seen = drive()
ssh = seen['ssh_commands']
check(len(ssh) >= 2, 'the fake saw the driver\'s ssh commands: %d' % len(ssh))
stop = [c for c in ssh if 'touch' in c[-1]]
check(len(stop) == 1 and stop[0][-1].startswith('/bin/sh -c ') and 'root@127.0.0.1' in stop[0], 'the remote stop command is wrapped in /bin/sh -c: %s' % (stop[0][-1] if stop else None))
for c in ssh:
    check(unprotected(c[-1]) == [], 'no unquoted $( ` ${ reaches a remote login shell (every ssh command the driver builds): %s' % c[-1][:120])
for name, argv_ in k6.plan(type('A', (), dict(slot=2, run_id='x', tier='11', blob=Path('b'), seed_local=None, seed_guest='/s', memory_mib=512, runtime_port=2223,
                                             vnc_port=None, bind='0.0.0.0', init_timeout=300, poweroff_wait=240, probes=True))())[1]:
    check(argv_[0] in ('up', 'sync', 'run', 'stage-inputs') or name in ('post-cleanup',), 'plan step %s goes through the kvm-kmod harness (its remote.py wraps run scripts in /bin/sh -c)' % name)
remote_py = (ROOT / 'scripts/kvm-kmod/remote.py').read_text()
check('"/bin/sh -c " + shlex.quote(script)' in remote_py, 'the harness wraps every run script in /bin/sh -c')

# ---- the stall/DEAD diagnostics never cut the census (one long JSON line) by characters --------------------------------------------------
census_lines = [l for l in script.splitlines() if 'snapshot census' in l or 'snapshot $k' in l]
check(census_lines and all('cut -c' not in l for l in census_lines), 'census snapshot lines have no `cut -c`: %s' % [l[:80] for l in census_lines])
check(any('head -c 2000000' in l and 'DIAG_CENSUS' in l for l in census_lines), 'DIAG_CENSUS is the full census (bounded by bytes only)')
# ---- the stall capture reads the lock-free evidence BEFORE any lease-taking snapshot (census/tasks wake a stranded idle CPU) -------------------------------
pre = script.find('PRE_LEASE')
first_lease_op = min(i for i in (script.find('for k in cpu ext-user census'), script.find('snapshot tasks'), script.find('snapshot census')) if i >= 0)
check(pre >= 0 and script.find('PRE_CORE') >= 0 and script.find('PRE_PROCSTAT') >= 0, 'stall pre-capture lines exist (PRE_LEASE/PRE_CORE/PRE_PROCSTAT)')
check(pre >= 0 and pre < first_lease_op, 'PRE_LEASE is captured before the first lease-taking snapshot (census/tasks)')
check("grep -a -i -E 'lkl|PID '" in script, 'PRE_PROCSTAT keeps the lkl-irq / lkl-task thread stacks')
print('core_k6_driver_host: %d failures' % fails)
sys.exit(1 if fails else 0)
