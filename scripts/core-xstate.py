#!/usr/bin/env python3
"""Per-task XSAVE image and fork under fragmented guest memory, on a native FreeBSD tier with the REAL guest kernel.

`fixtures/xstate_fork.c` (plus its 32-bit companion `fixtures/xstate_ia32.c`): `state` checks FPU/AVX state across fork, clone, signal frames, context
switches, exec, ptrace and a core dump; `frag` leaves the guest's free memory in single pages and then holds threads and forks.  A guest whose
task_struct needs a 32 KiB block is OOM-killed in `frag`.  XSTATE_CASES=failfork forces allocation failures inside fork; it needs a blob whose
kernel has the fault-injection options the fixture's header names.

  python3 scripts/core-xstate.py --slot N --tier 14 --blob build/core-smp/lkl-core.bin --ram-mib 512 --ncpus 4 --smp 4 --output artifacts/xstate.jsonl
"""
import importlib.util
import os
from pathlib import Path
import sys

ROOT = Path(__file__).resolve().parents[1]
spec = importlib.util.spec_from_file_location('core_blkprobe', ROOT / 'scripts/core-blkprobe.py')
bp = importlib.util.module_from_spec(spec)
sys.modules['core_blkprobe'] = bp
spec.loader.exec_module(bp)
base, common = bp.base, bp.common

FIXTURE = '/mnt/fixtures/xstate_fork-linux'
THREADS, FORKS = 1000, 500


class Xstate(bp.Blkprobe):
    def __init__(self):
        common.Qualification.__init__(self, 'xstate')
        self.profile = 'full'
        self.scratch = None
        self.root_copy = None

    def boot_fixture_init(self):
        # The thread cap derived from guest RAM (about 400 at 512 MiB) is below what the fragmentation case holds.
        self.args.cmdline += ' lkl_thread_cap=4096'
        super().boot_fixture_init()

    def case(self, label, *argv):
        mark = len(self.console_text)
        pid = self.spawn('xs-' + label, FIXTURE, *argv)
        row = self.long_wait('xs-' + label + '-wait', pid, 300)
        out = self.console_text[mark:]
        rows = [r for r in common.objects(out) if r.get('fixture') == 'xstate_fork']
        self.emit(dict(kind='xstate-run', label=label, status=row.get('status'), rows=rows, output=out[-6000:]))
        kernel = self.logs('xs-' + label + '-log')
        self.emit(dict(kind='xstate-kernel', label=label, lines=[line for line in kernel.splitlines()
                       if 'task_struct' in line or 'oom-kill' in line or 'Out of memory' in line or 'page allocation failure' in line][:40]))
        self.check('xs-' + label, row.get('status') == 0 and any(r.get('event') == 'done' and r.get('failures') == 0 for r in rows),
                   dict(status=row.get('status'), out=out[-2000:]))
        bad = [line for line in kernel.splitlines() if bp.BAD_KERNEL.search(line)]
        self.check('xs-' + label + '-kernel-log-clean', not bad, bad[:12])


CASES = os.environ.get('XSTATE_CASES', 'state,frag').split(',')


def matrix(q):
    if 'state' in CASES:
        q.gate('xs-state', lambda: q.case('state', 'state', *os.environ.get('XSTATE_ONLY', '').split()))
    if 'frag' in CASES:
        q.gate('xs-frag', lambda: q.case('frag', 'frag', str(THREADS), str(FORKS)))
    if 'failfork' in CASES:
        q.gate('xs-failfork', lambda: q.case('failfork', 'failfork'))


def main():
    q = Xstate()
    q.args_extra = dict(pagecache_cycles=0, k0_cycles=1)
    q.planned = ['k0-loader', *('xs-' + case for case in CASES)]
    return base.run_guarded(q, matrix)


if __name__ == '__main__':
    sys.exit(main())
