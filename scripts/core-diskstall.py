#!/usr/bin/env python3
"""A stuck or slow host disk against the rest of the guest, on a native FreeBSD tier with the REAL guest kernel and the core's file backend (docs/PS5_DISK_STALL.md).

The core-test blob models the host disk (core/dev/dev_blk_file.c `file_test_model`): `blk_delay_mask=12` selects vdc (units 2) and vdd (3), `blk_stall_ms=S blk_stall_after_ms=A blk_stall_period_ms=P
blk_stall_repeat=N` stall every host call of those disks for S ms (the console's `bfstmpbu` / `BfsClSs2` / `nsid1_wa` host writes of 5-93 s), and `blk_stall_famine=1` couples the window to the host's
page famine that goes with it (every sleeping host allocation and kthread creation of the core waits for the window to end), because that is what froze the console's guest in the collector log
(the lease holder blocked in the host).  `fixtures/stall_probe.c` loads the modelled disk (an ext4 file system with four writers, fsyncs and sync(), or a swap device under a memory hog) and runs
probes that never touch it: timer, spin, alloc, thread, fork, exec, tmpfs, rootrd, kthread (loop device attach: the guest's kernel-thread creation) and otherfs (a write+fdatasync on the healthy scratch
disk).  The verdict is the longest latency of each probe whose operation STARTED in a stall window: a slow disk may only slow what waits for it.

  DISKSTALL_STALL_MS=8000 DISKSTALL_PERIOD_MS=20000 DISKSTALL_REPEAT=3 DISKSTALL_FAMINE=1 DISKSTALL_SCEN=fs,swap DISKSTALL_MAX_MS=500 DISKSTALL_WB_KIB=4096 DISKSTALL_POOL_OFF=0 \\
  python3 scripts/core-diskstall.py --slot N --tier 14 --blob build/<private>/lkl-core.bin --ram-mib 1024 --smp 4 --ncpus 4 --output artifacts/diskstall-<tag>.jsonl

NOT console evidence: the tier is a VM and its disk is a file on the VM's disk; the model reproduces the SHAPE of the console's stall, not Sony's BFS.
"""
import importlib.util
import base64
import json
import os
from pathlib import Path
import re
import subprocess
import sys
import time

ROOT = Path(__file__).resolve().parents[1]
spec = importlib.util.spec_from_file_location('core_blkprobe', ROOT / 'scripts/core-blkprobe.py')
bp = importlib.util.module_from_spec(spec)
sys.modules['core_blkprobe'] = bp
spec.loader.exec_module(bp)
base, common = bp.base, bp.common

FIXTURE = '/mnt/fixtures/stall_probe-linux'
DATA_MIB = 1100                    # vdc: ext4 (fs scenario)
SWAP_MIB = 1536                    # vdd: swap (swap scenario)
STALL_MS = int(os.environ.get('DISKSTALL_STALL_MS', '8000'))
AFTER_MS = int(os.environ.get('DISKSTALL_AFTER_MS', '3000'))
PERIOD_MS = int(os.environ.get('DISKSTALL_PERIOD_MS', '20000'))
REPEAT = int(os.environ.get('DISKSTALL_REPEAT', '3'))
FAMINE = os.environ.get('DISKSTALL_FAMINE', '1')
MAX_MS = int(os.environ.get('DISKSTALL_MAX_MS', '500'))
SCEN = os.environ.get('DISKSTALL_SCEN', 'fs,swap').split(',')
PROBES = os.environ.get('DISKSTALL_PROBES', '')                # comma list of probe names (default all) and the token `nowbt` (blk-wbt off on the modelled disk)
WB_KIB = os.environ.get('DISKSTALL_WB_KIB', '4096')       # the PS5's write-back ring (root 4 MiB, swap 32 MiB); 0 = the FreeBSD tier's write-through
LOGS_EVERY = int(os.environ.get('DISKSTALL_LOGS_EVERY', '6'))        # the harness reads the core log and the console every N polls of the probe (0.5 s each)
SAMPLER_ON = os.environ.get('DISKSTALL_SAMPLER', '0') == '1'            # a 5 Hz sampler of the core's host threads inside the FreeBSD VM; the samples inside every >= 1.5 s gap the probes report are kept
PROCSTAT = False
SNAP = os.environ.get('DISKSTALL_SNAP', '1') == '1'                # lease and host-thread snapshots while the probe runs
POOL_OFF = os.environ.get('DISKSTALL_POOL_OFF', '0') == '1'   # the "before" of the A/B: no spare kthreads, no object reserve (test blobs only)
ARM_KIB = 1048576                  # 1 GiB: the doorbell reads of the probe
SECS = AFTER_MS / 1000 + PERIOD_MS / 1000 * REPEAT + 3


class Diskstall(bp.Blkprobe):
    def __init__(self):
        common.Qualification.__init__(self, 'diskstall')
        self.profile = 'full'
        self.scratch = None
        self.root_copy = None

    def boot_fixture_init(self):
        w = self.work
        self.run('diskstall-images', f'rm -f {w}/data.img {w}/swap.img && truncate -s {DATA_MIB}m {w}/data.img && mke2fs -q -t ext4 -F {w}/data.img && truncate -s {SWAP_MIB}m {w}/swap.img', 300)
        model = (f'blk_delay_mask=12 blk_stall_ms={STALL_MS} blk_stall_after_ms={AFTER_MS} blk_stall_period_ms={PERIOD_MS} blk_stall_repeat={REPEAT} '
                 f'blk_stall_arm_kib={ARM_KIB} blk_stall_famine={FAMINE} blk_wb_kib={WB_KIB} ' + ('host_pool_off=1 ' if POOL_OFF else '') + os.environ.get('DISKSTALL_CMDLINE', ''))
        self.args.cmdline = (self.args.cmdline + ' ' + model).strip()
        boot = ['boot', '--ram-mib', str(self.args.ram_mib), '--cmdline', self.args.cmdline, '--mount-root', '--early-mounts', '--root-disk', '0', '--root-fstype', 'ext4', '--mount', '1:ext4:/mnt',
                '--disk-ro', self.args.root_image, '--disk-rw', self.scratch, '--disk-rw', w + '/data.img', '--disk-rw', w + '/swap.img', '--disk-swap',
                '--init', self.args.init, '--init-arg', self.args.init,
                '--init-arg', '--service', '--init-arg', self.fixture_dir_linux + '/systemd_service_proof-linux']
        self.control('boot', *boot)
        self.booted = True
        rows = self.control('boot-state', 'state')
        self.check('core-running', any(row.get('operation') == 'state' and row.get('state') == 2 for row in rows), rows)
        deadline = time.monotonic() + 30
        while True:
            console = self.logs('pid1-ready-console')
            ready = [row for row in common.objects(console) if row.get('fixture') == 'kmod_init' and row.get('event') == 'ready']
            if ready:
                self.check('linux-pid1-ready', ready[-1].get('ok') is True and ready[-1].get('linux_pid') == 1, ready[-1])
                break
            if time.monotonic() >= deadline:
                self.check('linux-pid1-ready', False, 'PID 1 readiness marker missing: ' + console[-4000:], blocked=True)
            time.sleep(0.2)
        self.assert_no_helpers('process-tree-before')

    SAMPLER = r"""rm -f /tmp/ps.stop
exec >> /tmp/ps.log 2>&1
while [ ! -f /tmp/ps.stop ]; do
 echo "T $(date +%s.%N | cut -c1-14)"
 ps -axH -o tid,state,wchan,pri,comm 2>/dev/null | grep ' lkl' | awk '$5=="lkl/lkl-task"{c[$2" "$3]++;next}{print}END{for(k in c)print "task",k,c[k]}'
 sleep 0.2
done
"""

    def sampler_start(self):
        """A shell loop in the FreeBSD VM sampling the core's host threads five times a second into /tmp/ps.log: no ctl op, no lease.  Started as its own background `kvm-kmod run` (a `run` returns
        when its command's channel closes, so it cannot start a daemon), ended by /tmp/ps.stop."""
        b64 = base64.b64encode(self.SAMPLER.encode()).decode()
        self.run('ds-sampler-start', f'rm -f /tmp/ps.log /tmp/ps.stop; echo {b64} | b64decode -r > /tmp/ps.sh', limit=30, required=False)
        self.sampler_proc = subprocess.Popen([sys.executable, str(ROOT / 'scripts/kvm-kmod.py'), 'run', '--slot', str(self.args.slot), '--host', self.args.host, '--timeout', '1700', '--', 'sh /tmp/ps.sh'],
                                             cwd=ROOT, stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        time.sleep(3)
        row = self.run('ds-sampler-clock', 'date +%s.%N', limit=30, required=False)
        return float((row.get('stdout') or '0').split()[0])

    def sampler_extract(self, t0, gaps):
        """The whole sampler log (state / wait channel of every non-carrier thread of the core, a count per state / wait channel of the carriers, five times a second) when a probe reported a gap of 1.5 s or more;
        aligned offline: the gaps are probe-relative, the samples absolute (t0 is the clock before the probe was spawned)."""
        text = ''
        self.run('ds-sampler-stop', 'touch /tmp/ps.stop', limit=30, required=False)
        try:
            self.sampler_proc.wait(timeout=30)
        except Exception:
            self.sampler_proc.kill()
        if gaps:
            row = self.run('ds-sampler-extract', 'head -c 3000000 /tmp/ps.log', limit=120, required=False)
            text = row.get('stdout', '')
        return [dict(gaps=gaps, text=text)]

    def long_wait(self, step, pid, seconds):
        # as core-blkprobe's, plus the CPU lease of every CPU once a second while a `run` probe is on (who holds each token, for how long, in what host operation)
        deadline = time.monotonic() + seconds
        t0 = time.monotonic()
        self.snaps = []
        self.polls = 0
        while True:
            self.polls += 1
            if self.polls % LOGS_EVERY == 0:
                self.logs(step + '-console')
            rows = self.control(step, 'wait', '--nohang', str(pid))
            row = next((v for v in reversed(rows) if v.get('operation') == 'wait'), None)
            self.check(step + '-result', row is not None, rows, blocked=True)
            if row.get('pid') != 0:
                self.logs(step + '-final-console')
                return row
            if '-run-' in step and SNAP:
                at = round(time.monotonic() - t0, 1)
                try:
                    if PROCSTAT:                                    # outside the core: the host kernel's view of its threads, no ctl op, no lease
                        row = self.run(step + '-ps', 'procstat -kka 2>&1 | grep -i lkl | cut -c1-170', limit=60, required=False)
                        self.snaps.append((at, [], '', row.get('stdout', '')[:60000]))
                    else:
                        snap = self.control(step + '-lease', 'snapshot', 'lease', '--cpus')
                        thr = self.control(step + '-thr', 'snapshot', 'core', '--threads')
                        self.snaps.append((at, [r for r in snap if r.get('operation') != 'result'][:3], json.dumps(thr)[:30000], ''))
                except Exception as exc:                           # a wedged lease refuses the snapshot (EBUSY after the ctl budget): that is the evidence
                    self.snaps.append((at, str(exc)[:300], '', ''))
            if time.monotonic() >= deadline:
                self.check('linux-pid1-ready', False, 'PID 1 readiness marker missing: ' + console[-4000:], blocked=True)
            time.sleep(0.2)
        self.assert_no_helpers('process-tree-before')

    def long_wait(self, step, pid, seconds):
        # as core-blkprobe's, plus the CPU lease of every CPU once a second while a `run` probe is on (who holds each token, for how long, in what host operation)
        deadline = time.monotonic() + seconds
        t0 = time.monotonic()
        self.snaps = []
        self.polls = 0
        while True:
            self.polls += 1
            if self.polls % LOGS_EVERY == 0:
                self.logs(step + '-console')
            rows = self.control(step, 'wait', '--nohang', str(pid))
            row = next((v for v in reversed(rows) if v.get('operation') == 'wait'), None)
            self.check(step + '-result', row is not None, rows, blocked=True)
            if row.get('pid') != 0:
                self.logs(step + '-final-console')
                return row
            if '-run-' in step and SNAP:
                at = round(time.monotonic() - t0, 1)
                try:
                    snap = self.control(step + '-lease', 'snapshot', 'lease', '--cpus')
                    thr = self.control(step + '-thr', 'snapshot', 'core', '--threads')
                    ps = self.run(step + '-ps', 'procstat -kka 2>&1 | grep -i lkl | cut -c1-170', limit=400, required=False) if PROCSTAT else ''
                    self.snaps.append((at, [r for r in snap if r.get('operation') != 'result'][:3], json.dumps(thr)[:30000], ps))
                except Exception as exc:                           # a wedged lease refuses the snapshot (EBUSY after the ctl budget): that is the evidence
                    self.snaps.append((at, str(exc)[:300], ''))
            if time.monotonic() >= deadline:
                self.any_timeout = True
                raise common.Failure(step + ': Linux WAIT deadline exceeded')
            time.sleep(0.5)

    def probe(self, label, *argv, seconds=300):
        mark = len(self.console_text)
        pid = self.spawn('ds-' + label, FIXTURE, *argv)
        row = self.long_wait('ds-' + label + '-wait', pid, seconds)
        return row, self.console_text[mark:]


def lines(text, event):
    return [r for r in common.objects(text) if r.get('fixture') == 'stall_probe' and r.get('event') == event]


def hung_blocks(log, limit=16, depth=44):
    """The guest's hung-task reports (5 s timeout in the shipped config) with their stacks: where the blocked tasks sit."""
    rows = log.splitlines()
    blocks = []
    for i, line in enumerate(rows):
        if 'blocked for more than' in line and len(blocks) < limit:
            blocks.append(rows[i:i + depth])
    return blocks


def matrix(q):
    nodes = {}

    def devs():
        row, out = q.probe('devs', 'devs', seconds=60)
        found = lines(out, 'dev')
        for key, mib in (('fs', DATA_MIB), ('swap', SWAP_MIB)):
            match = [d['name'] for d in found if d.get('sectors') == str(mib * 2048)]
            q.check('ds-disk-' + key, len(match) == 1, dict(devs=found, want=mib * 2048), blocked=True)
            nodes[key] = '/dev/' + match[0]
        q.emit(dict(kind='diskstall-setup', pool_off=POOL_OFF, wb_kib=WB_KIB, nodes=nodes, stall_ms=STALL_MS, after_ms=AFTER_MS, period_ms=PERIOD_MS, repeat=REPEAT, famine=FAMINE, max_ms=MAX_MS))
    q.gate('ds-devs', devs)

    def scenario(scen):
        def run():
            row, out = q.probe('dirty-' + scen, 'dirty', seconds=60)
            q.emit(dict(kind='diskstall-dirty', scenario=scen, dirty=lines(out, 'dirty')))
            t_sampler = q.sampler_start() if SAMPLER_ON else 0
            row, out = q.probe('run-' + scen, 'run', scen, nodes[scen], str(SECS), str(ARM_KIB), str(AFTER_MS), str(STALL_MS), str(PERIOD_MS), PROBES, seconds=int(SECS) + 400)
            probes, load = lines(out, 'probe'), lines(out, 'load')
            if SAMPLER_ON:
                q.emit(dict(kind='diskstall-freeze', scenario=scen, t0=t_sampler, samples=q.sampler_extract(t_sampler, [g for g in lines(out, 'gap') if g['ms'] >= 1500])))
            ua, uaerr = lines(out, 'ua'), lines(out, 'uaerr')
            q.emit(dict(kind='diskstall-ua', scenario=scen, ua=ua, uaerr=uaerr))
            q.emit(dict(kind='diskstall-lease', scenario=scen, snaps=q.snaps))
            q.emit(dict(kind='diskstall-run', scenario=scen, status=row.get('status'), probes=probes, load=load[-1] if load else None, errors=lines(out, 'error'), notes=lines(out, 'note'), gaps=lines(out, 'gap')))
            log = q.logs(f'ds-{scen}-log')                 # before any check: a failed check raises
            q.emit(dict(kind='diskstall-model', scenario=scen, lines=[line[:200] for line in log.splitlines() if 'test stall model' in line][-12:], hung_reports=sum('blocked for more than' in line for line in log.splitlines()),
                        wrec=[line[:230] for line in log.splitlines() if 'wrec slow' in line][:24], lease=[line[:230] for line in log.splitlines() if 'lease' in line.lower() and ('trip' in line or 'long' in line)][:8],
                        hung=hung_blocks(log), trim=[line[:200] for line in log.splitlines() if 'trim cap_mib' in line][-6:], freeze=[line[:200] for line in log.splitlines() if 'freezewatch' in line or 'core: timers armed' in line or (re.search(r'(thr|ept) td=', line) and ' wait=none:' not in line)][:600], famine_sites=[line[:200] for line in log.splitlines() if 'famine gate' in line][:30], wakewd=sorted({line[:230] for line in log.splitlines() if ('ps5: eptwatch' in line) or 'ps5: wakewd' in line and (' timer_late ' in line or ' word_lost ' in line or ' mutex_lost ' in line or ' sem_' in line or ' rq ' in line or 'wakewd-sched' in line)})[:200], life=[line[:400] for line in log.splitlines() if 'host thr=' in line][-1:]))
            q.check(f'ds-{scen}-completed', row.get('status') == 0 and bool(load) and (bool(probes) or 'uaccess' in PROBES), dict(status=row.get('status'), out=out[-600:]))
            if 'uaccess' in PROBES:                          # the uaccess stress (stall_probe.c ua_*): data integrity and only EFAULT / short counts, no SIGSEGV
                q.check(f'ds-{scen}-uaccess-clean', bool(ua) and ua[-1].get('bad') == 0 and not uaerr, dict(ua=ua[-1:], uaerr=uaerr[:12]))
            bad = [line for line in log.splitlines() if bp.BAD_KERNEL.search(line)]
            q.check(f'ds-{scen}-kernel-log-clean', not bad, bad[:12])
            slow = {p['name']: p.get('max_in_us', 0) / 1000 for p in probes if p.get('judged') and p.get('n_in', 0) > 0 and p.get('max_in_us', 0) > MAX_MS * 1000}
            q.check(f'ds-{scen}-no-probe-over-{MAX_MS}ms', not slow, dict(over_ms=slow))
        return run
    for scen in SCEN:
        q.gate('ds-run-' + scen, scenario(scen))


def main():
    q = Diskstall()
    q.args_extra = dict(pagecache_cycles=0, k0_cycles=1)
    q.planned = ['k0-loader', 'ds-devs'] + ['ds-run-' + s for s in SCEN]
    return base.run_guarded(q, matrix)


if __name__ == '__main__':
    sys.exit(main())
