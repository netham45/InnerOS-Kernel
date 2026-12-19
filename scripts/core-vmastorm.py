#!/usr/bin/env python3
"""Per-VMA lock in the guest's page-fault handler under a multi-threaded fault storm with mmap/munmap/mprotect churn, on a native FreeBSD tier with the REAL SMP guest kernel.

`fixtures/vma_fault_storm.c`: N fault threads own disjoint pages of an anonymous, a private-file and a "victim" region (the churn threads flip its protection) and verify every value they read; M churn
threads mmap, touch, mprotect (split and merge), verify and munmap small anonymous regions next to them (mmap_lock writers and VMA merges while the faulters run).  The fixture switches the first step of
`lkl_kernel_page_fault` (try the per-VMA lock before mmap_lock, as the x86 handler does) with the kernel kill switch /sys/module/kernel/parameters/lkl_vma_lock and reads /proc/lkl_fsplit around
each run: the mmap_lock acquisition counts and cycles (fast < 2^16 cycles, slow = slept), the handle_mm_fault outcome split and the VMA-lock success / retry / fallback counters.

  vs-matrix   {churn 0, 2, 4} x lock {off, on, off, on} (interleaved), each run verified (bad == 0, no kernel splat); every run's mmap-lock wait and fault latency go to the ledger
  vs-soak     one long run with the lock on, more threads (correctness under churn)
  vs-compare  the on / off comparison rows: mmap_lock slow waits and wait cycles, touches/s, p99

Needs an SMP blob built with -DLKL_FAULT_SPLIT=1 (core/build/private.py --smp 1 --core-test 1 --kcflags=-DLKL_FAULT_SPLIT=1) and `--smp N --ncpus N` (N >= 4).  NOT console evidence.

  VS_SECS=N (default 8)  python3 scripts/core-vmastorm.py --slot N --tier 14 --blob build/<private>/lkl-core.bin --ram-mib 2048 --smp 4 --ncpus 4 --output artifacts/vmastorm-<tier>.jsonl
"""
import importlib.util
import json
import os
from pathlib import Path
import re
import sys
import time

ROOT = Path(__file__).resolve().parents[1]
spec = importlib.util.spec_from_file_location('core_smoke_base', ROOT / 'scripts/core-smoke.py')
base = importlib.util.module_from_spec(spec)
sys.modules['core_smoke_base'] = base
spec.loader.exec_module(base)
common = base.common

BAD_KERNEL = re.compile(r'(?i)(Out of memory|oom-kill|\bOops\b|BUG:|WARNING: CPU|Kernel panic|general protection|Killed process|rcu.*stall|soft lockup|hung task)')
SECS = os.environ.get('VS_SECS', '8')
FIXTURE = '/mnt/fixtures/vma_fault_storm-linux'
FILE = '/mnt/vfs.dat'
MIB = '64'
# /proc/lkl_fsplit order (kernel mm_fault.inc lkl_fsplit_show): five groups of fast_n fast_cycles slow_n slow_cycles, then vma ok / retry / other
IDX = dict(minor=0, retry=4, major=8, mmap=12, fault=16)


class Storm(base.Smoke):
    def __init__(self):
        common.Qualification.__init__(self, 'vmastorm')
        self.profile = 'full'
        self.scratch = None
        self.root_copy = None

    def boot_fixture_init(self):
        boot = ['boot', '--ram-mib', str(self.args.ram_mib), '--cmdline', self.args.cmdline, '--mount-root', '--early-mounts', '--root-disk', '0', '--root-fstype', 'ext4', '--mount', '1:ext4:/mnt',
                '--disk-ro', self.args.root_image, '--disk-rw', self.scratch,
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

    def long_wait(self, step, pid, seconds):
        deadline = time.monotonic() + seconds
        while True:
            self.logs(step + '-console')
            rows = self.control(step, 'wait', '--nohang', str(pid))
            row = next((v for v in reversed(rows) if v.get('operation') == 'wait'), None)
            self.check(step + '-result', row is not None, rows, blocked=True)
            if row.get('pid') != 0:
                self.logs(step + '-final-console')
                return row
            if time.monotonic() >= deadline:
                self.any_timeout = True
                raise common.Failure(step + ': Linux WAIT deadline exceeded')
            time.sleep(0.5)

    def probe(self, label, *argv, seconds=300):
        mark = len(self.console_text)
        pid = self.spawn('vs-' + label, FIXTURE, *argv)
        row = self.long_wait('vs-' + label + '-wait', pid, seconds)
        return row, self.console_text[mark:]


def events(text, event):
    return [r for r in common.objects(text) if r.get('fixture') == 'vma_fault_storm' and r.get('event') == event]


def group(delta, name):
    i = IDX[name]
    return dict(fast_n=delta[i], fast_cycles=delta[i + 1], slow_n=delta[i + 2], slow_cycles=delta[i + 3])


def run_one(q, rows, churn, lock, faulters='8', secs=None, mib=MIB, label=None):
    label = label or f'c{churn}-lock{lock}'
    row, out = q.probe(label, 'run', secs or SECS, faulters, str(churn), mib, FILE, lock, seconds=int(secs or SECS) + 120)
    res, spl = events(out, 'result'), events(out, 'fsplit')
    r = res[-1] if res else None
    s = spl[-1] if spl else None
    ok = row.get('status') == 0 and r is not None and r.get('ok') is True
    entry = dict(kind='vmastorm-run', label=label, churn=churn, lock=lock, status=row.get('status'), result=r, split=None)
    if s and len(s.get('delta', [])) >= 23:
        d = s['delta']
        entry['split'] = dict(vma_lock=s.get('vma_lock'), mmap=group(d, 'mmap'), minor=group(d, 'minor'), retry=group(d, 'retry'), major=group(d, 'major'), fault=group(d, 'fault'),
                              vma_ok=d[20], vma_retry=d[21], vma_other=d[22])
    q.emit(entry)
    q.check('vs-run-' + label, ok, dict(status=row.get('status'), out=out[-600:]))
    rows.append(entry)
    return entry


def matrix(q):
    rows = []

    def knob():
        row, out = q.probe('knob', 'run', '1', '2', '1', '8', FILE, '1', seconds=120)
        spl = events(out, 'fsplit')
        q.check('vs-knob-present', bool(spl) and spl[-1].get('vma_lock') in ('Y', 'N') and spl[-1].get('n', 0) >= 23,
                dict(spl=spl[-1:] if spl else None, out=out[-400:]), blocked=True)
    q.gate('vs-knob', knob)

    def runs():
        for churn in (0, 2, 4):
            for lock in ('0', '1', '0', '1'):
                run_one(q, rows, churn, lock)
        log = q.logs('vs-log')
        bad = [line for line in log.splitlines() if BAD_KERNEL.search(line)]
        q.check('vs-kernel-log-clean', not bad, bad[:12])
    q.gate('vs-matrix', runs)

    def soak():
        e = run_one(q, rows, 4, '1', faulters='12', secs=str(int(SECS) * 4), mib='96', label='soak-lock1')
        q.check('vs-soak-vma-lock-used', bool(e['split']) and e['split']['vma_ok'] > 0, e['split'])
        log = q.logs('vs-soak-log')
        bad = [line for line in log.splitlines() if BAD_KERNEL.search(line)]
        q.check('vs-soak-kernel-log-clean', not bad, bad[:12])
    q.gate('vs-soak', soak)

    def knobs():
        """syscall-heavy threads (write / read / getrusage / sched_yield: every call takes and ends the lease) with each kernel kill switch off / on / off / on: no failure, the knob really flips, throughput in the ledger."""
        res = {}
        for knob in ('lkl_park_fast', 'lkl_lend_once'):
            for state in ('0', '1', '0', '1'):
                row, out = q.probe('sys-%s-%s' % (knob, state), 'sys', SECS, '8', knob, state, seconds=int(SECS) + 120)
                evs = events(out, 'sysresult')
                r = evs[-1] if evs else None
                q.check('vs-sys-%s-%s' % (knob, state), row.get('status') == 0 and r is not None and r.get('ok') is True and r.get('state') == ('Y' if state == '1' else 'N'),
                        dict(status=row.get('status'), out=out[-400:]))
                if r:
                    res.setdefault(knob, {}).setdefault(state, []).append(r['ops_per_s'])
        q.emit(dict(kind='vmastorm-knobs', ops_per_s=res))
        log = q.logs('vs-knobs-log')
        bad = [line for line in log.splitlines() if BAD_KERNEL.search(line)]
        q.check('vs-knobs-kernel-log-clean', not bad, bad[:12])
    q.gate('vs-knobs', knobs)

    def compare():
        out = {}
        for churn in (0, 2, 4):
            for lock in ('0', '1'):
                sel = [r for r in rows if r['churn'] == churn and r['lock'] == lock and r['label'].startswith('c') and r['split']]
                if not sel:
                    continue
                tot = lambda f: sum(f(r) for r in sel)
                out[f'churn{churn}-lock{lock}'] = dict(
                    runs=len(sel),
                    touches_per_s=round(tot(lambda r: r['result']['touches_per_s']) / len(sel)),
                    churn_ops_per_s=round(tot(lambda r: r['result']['churn_ops_per_s']) / len(sel)),
                    p99_us=max(r['result']['p99_us'] for r in sel), p999_us=max(r['result']['p999_us'] for r in sel),
                    faults=tot(lambda r: r['split']['fault']['fast_n'] + r['split']['fault']['slow_n']),
                    mmap_lock_calls=tot(lambda r: r['split']['mmap']['fast_n'] + r['split']['mmap']['slow_n']),
                    mmap_lock_slow_calls=tot(lambda r: r['split']['mmap']['slow_n']),
                    mmap_lock_cycles=tot(lambda r: r['split']['mmap']['fast_cycles'] + r['split']['mmap']['slow_cycles']),
                    vma_ok=tot(lambda r: r['split']['vma_ok']), vma_retry=tot(lambda r: r['split']['vma_retry']), vma_other=tot(lambda r: r['split']['vma_other']),
                    bad=tot(lambda r: r['result']['bad'] + r['result']['churn_bad']))
        q.emit(dict(kind='vmastorm-summary', rows=out))
        q.check('vs-compare-have-rows', len(out) == 6, sorted(out))
        q.check('vs-lock-used-when-on', all(v['vma_ok'] > 0 for k, v in out.items() if k.endswith('lock1')), {k: v['vma_ok'] for k, v in out.items()})
        q.check('vs-lock-unused-when-off', all(v['vma_ok'] == 0 for k, v in out.items() if k.endswith('lock0')), {k: v['vma_ok'] for k, v in out.items()})
        per = lambda k: out[k]['mmap_lock_calls'] / max(1, out[k]['faults'])
        q.check('vs-mmap-lock-drop', all(per(f'churn{c}-lock1') < 0.25 * per(f'churn{c}-lock0') for c in (0, 2, 4) if f'churn{c}-lock1' in out and f'churn{c}-lock0' in out),
                {k: round(per(k), 4) for k in out})
        q.check('vs-no-corruption', all(v['bad'] == 0 for v in out.values()), {k: v['bad'] for k, v in out.items()})
    q.gate('vs-compare', compare)


def main():
    q = Storm()
    q.args_extra = dict(pagecache_cycles=0, k0_cycles=1)
    q.planned = ['k0-loader', 'vs-knob', 'vs-matrix', 'vs-soak', 'vs-knobs', 'vs-compare']
    return base.run_guarded(q, matrix)


if __name__ == '__main__':
    sys.exit(main())
