#!/usr/bin/env python3
"""Synchronous faults delivered to a Wine-style SIGSEGV handler that rewrites the context, in the LKL VM: is what the kernel resumes exact?

`fixtures/sigfault_wine.c` (the same binary passes on a native Linux, which is its oracle): per thread, on a sigaltstack, with every general register, ymm0-15, MXCSR and the x87 control word live,
it faults (a read at 0xffffffffffffffe8 and at NULL, an instruction fetch at NULL, a write to a PROT_NONE and to a read-only page, a non-canonical #GP) and a handler does what Wine's segv_handler
does: rewrite RIP / RSP / rax / rcx / rdx / r12 / MXCSR / FCW and every xmm+ymm in the signal frame and return.  The resumed code stores everything it sees; the retry cases repair the page and
return untouched.  See the file for the list of checks.  Context of the run: Borderlands 4 takes a first SIGSEGV at 0xffffffffffffffe8 and then faults at RIP 0 forever (43 M faults).

  sf-run   threads x iterations (the fixture's default mix, then a heavier one), every run must report ok with zero mismatches; the guest kernel log must stay clean
  sf-soak  one long run (SF_SECS-independent: SF_ITERS iterations per case per thread, default 60000, 8 threads) - the 43 M faults of BL4 are a duration, not a different case

Needs an SMP blob (core/build/private.py --smp 1 --core-test 1).  NOT console evidence.

  SF_ITERS=N  python3 scripts/core-sigfault.py --slot N --tier 14 --blob build/<private>/lkl-core.bin --ram-mib 2048 --smp 4 --ncpus 4 --output artifacts/sigfault-<tier>.jsonl
"""
import importlib.util
import os
from pathlib import Path
import re
import sys

ROOT = Path(__file__).resolve().parents[1]
spec = importlib.util.spec_from_file_location('core_vmastorm_base', ROOT / 'scripts/core-vmastorm.py')
vs = importlib.util.module_from_spec(spec)
sys.modules['core_vmastorm_base'] = vs
spec.loader.exec_module(vs)
base, common = vs.base, vs.common

FIXTURE = '/mnt/fixtures/sigfault_wine-linux'
ITERS = os.environ.get('SF_ITERS', '60000')
BAD_KERNEL = re.compile(r'(?i)(Out of memory|oom-kill|\bOops\b|BUG:|WARNING: CPU|Kernel panic|Killed process|rcu.*stall|soft lockup|hung task)')


class Sig(vs.Storm):
    def __init__(self):
        common.Qualification.__init__(self, 'sigfault')
        self.profile = 'full'
        self.scratch = None
        self.root_copy = None

    def k0(self):
        """The K0 loader rejection cases are scripts/core-k0.py's business; this test needs the loaded core, not a proof of the loader."""

    def probe(self, label, *argv, seconds=300):
        mark = len(self.console_text)
        pid = self.spawn('sf-' + label, FIXTURE, *argv)
        row = self.long_wait('sf-' + label + '-wait', pid, seconds)
        return row, self.console_text[mark:]


def events(text, event):
    return [r for r in common.objects(text) if r.get('fixture') == 'sigfault_wine' and r.get('event') == event]


def run_one(q, label, threads, iters, seconds):
    row, out = q.probe(label, str(threads), str(iters), seconds=seconds)
    res, bad = events(out, 'result'), events(out, 'mismatch')
    r = res[-1] if res else None
    ok = row.get('status') == 0 and r is not None and r.get('ok') is True and r.get('mismatches') == 0 and not bad
    q.emit(dict(kind='sigfault-run', label=label, threads=threads, iters=iters, status=row.get('status'), result=r, mismatches=[b.get('what') for b in bad[:12]]))
    q.check('sf-' + label, ok, dict(status=row.get('status'), result=r, mismatches=[b.get('what') for b in bad[:8]], out=out[-500:]))
    return r


def suite(q):
    def runs():
        for threads, iters in ((1, 3000), (4, 6000), (8, 4000)):
            run_one(q, f't{threads}', threads, iters, 600)
        log = q.logs('sf-log')
        bad = [line for line in log.splitlines() if BAD_KERNEL.search(line)]
        q.check('sf-kernel-log-clean', not bad, bad[:12])
    q.gate('sf-run', runs)

    def soak():
        r = run_one(q, 'soak', 8, int(ITERS), 3000)
        q.check('sf-soak-faults', bool(r) and r.get('faults', 0) >= 8 * int(ITERS) * 9, r)
        log = q.logs('sf-soak-log')
        bad = [line for line in log.splitlines() if BAD_KERNEL.search(line)]
        q.check('sf-soak-kernel-log-clean', not bad, bad[:12])
    q.gate('sf-soak', soak)


def main():
    q = Sig()
    q.args_extra = dict(pagecache_cycles=0, k0_cycles=1)
    q.planned = ['k0-loader', 'sf-run', 'sf-soak']
    return base.run_guarded(q, suite)


if __name__ == '__main__':
    sys.exit(main())
