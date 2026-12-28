#!/usr/bin/env python3
"""How long a game's first use of something takes while it goes on playing, with the console's CPU sharing and the console's disk, in the core VM (fixtures/first_use.c).

FreeBSD's scheduler favours threads that slept, the PS5's does not, so the loader module is asked for the console's rules (kern.lkl_loader.console_sched, kmod/lkl_loader/lkl_tables.c): 1 = a woken thread waits
behind the computing ones, 2 = it goes first where core/include/lkl_wake_first.h allows it.  The disk is the model of Sony's (blk_bfs=1).  Not console speed: 8 CPUs, and turns of 8 ms instead of 4.

  fu-load    a cold set of 256 KiB pieces: with nothing beside it, then beside a game that is played and beside one that builds shaders, by turns with 1 and 2, FIRST_USE_REPEATS times each (default 2)
  fu-fair    more threads in system calls than CPUs, with 2: every one gets its turns (fixtures/lease_fairness.c)
  fu-starve  more threads that sleep often than the CPUs can serve, beside computing ones: with 2, no computing thread may be without a CPU for longer than FIRST_USE_PAUSE_MS (default 200)

  python3 scripts/core-first-use.py --slot N --tier 14 --smp 8 --ncpus 8 --ram-mib 1024 --blob build/<private>/lkl-core.bin --output artifacts/first-use.jsonl
"""
import importlib.util
import os
from pathlib import Path
import sys

ROOT = Path(__file__).resolve().parents[1]
spec = importlib.util.spec_from_file_location('core_thrash_base', ROOT / 'scripts/core-thrash.py')
th = importlib.util.module_from_spec(spec)
sys.modules['core_thrash_base'] = th
spec.loader.exec_module(th)
base, common = th.base, th.common
common.ASM_FIXTURES = ('systemd_service_proof', 'hello')
common.C_FIXTURES = ('kmod_init', 'first_use', 'lease_fairness')

REPEATS = int(os.environ.get('FIRST_USE_REPEATS', '2'))
PAUSE_MS = float(os.environ.get('FIRST_USE_PAUSE_MS', '200'))
PIECES = 600
BESIDE = {'played': (5, 4, 12), 'shaders': (7, 8, 12)}               # computing threads, half-busy ones, ones that ask the server; on 8 CPUs, near the console's waits in both cases
MIXES = ((2, 40, 450, 550), (2, 64, 200, 800), (1, 128, 100, 900))  # computing threads; others, their run and sleep in us
DISK = '/dev/vdc'
RULES = {1: 'waits', 2: 'first'}


class FirstUse(th.Thrash):
    def __init__(self):
        super().__init__()
        common.Qualification.__init__(self, 'first-use')

    def run(self, step, command, *args, **options):
        if step == 'load-module':
            command = 'kenv kern.lkl_loader.console_sched=1 && sysctl kern.sched.preempt_thresh=223 kern.sched.slice=1 && ' + command
        return super().run(step, command, *args, **options)

    def rule(self, rule):
        self.run(f'fu-rule-{RULES[rule]}', f'sysctl kern.lkl_loader.console_sched={rule}')

    def probe(self, label, event, *argv, seconds=300):
        mark = len(self.console_text)
        pid = self.spawn('fu-' + label, '/mnt/fixtures/first_use-linux', event, *map(str, argv))
        row = self.long_wait('fu-' + label + '-wait', pid, seconds)
        got = [r for r in common.objects(self.console_text[mark:]) if r.get('fixture') == 'first_use']
        self.check('fu-' + label, row.get('status') == 0 and got and got[-1].get('ok') is True and got[-1].get('event') == event, dict(row=row, got=got))
        return got[-1]


def suite(q):
    def load():
        first = 0

        def one(label, rule, beside):
            nonlocal first
            r = q.probe(label, 'load', DISK, PIECES, first, *beside, seconds=600)
            first += PIECES
            q.emit(dict(kind='first-use', beside=label, rule=rule, result=r))
            return r

        one('alone', None, (0, 0, 0))
        for name, beside in BESIDE.items():
            got = {1: [], 2: []}
            for n in range(REPEATS):
                for rule in (1, 2) if n % 2 == 0 else (2, 1):
                    q.rule(rule)
                    got[rule].append(one(f'{name}-{RULES[rule]}-{n}', RULES[rule], beside))
            asked = {rule: sum(r['asked_s'] for r in got[rule]) for rule in got}         # the one that reads; the others that ask read no files and wait their turn
            q.check(f'fu-load-{name}-answered-first', asked[2] * 1.5 < asked[1], asked)
            took = {rule: sum(r['seconds'] for r in got[rule]) for rule in got}
            q.check(f'fu-load-{name}-faster', name != 'shaders' or took[2] * 1.5 < took[1], took)
    q.gate('fu-load', load)

    def starve():
        for mix in MIXES:
            for rule in RULES:
                q.rule(rule)
                r = q.probe('starve-%d-%d-%s' % (mix[0], mix[1], RULES[rule]), 'starve', 10, *mix, seconds=60)
                q.emit(dict(kind='first-use-starve', rule=RULES[rule], result=r))
                q.check('fu-pause-%d-%d-%s' % (mix[0], mix[1], RULES[rule]), rule != 2 or r['longest_pause_ms'] <= PAUSE_MS, r)
    q.gate('fu-starve', starve)

    def fair():
        q.rule(2)
        pid = q.spawn('fu-fair', '/mnt/fixtures/lease_fairness-linux', '24', '10')
        row = q.long_wait('fu-fair-wait', pid, 60)
        q.check('fu-fair-served', row.get('status') == 0, dict(row=row, out=q.console_text[-600:]))
    q.gate('fu-fair', fair)

    bad = [line for line in q.logs('fu-log').splitlines() if th.BAD_KERNEL.search(line)]
    q.check('fu-kernel-log-clean', not bad, bad[:12])


def main():
    th.DATA_MIB = (REPEATS * 2 * len(BESIDE) + 1) * PIECES // 4 + 1
    th.SWAP_MIB = 64
    if '--cmdline' not in sys.argv:
        sys.argv += ['--cmdline', 'loglevel=7 blk_bfs=1 blk_bfs_map_shift=33']
    q = FirstUse()
    q.args_extra = dict(pagecache_cycles=0, k0_cycles=0)
    q.planned = ['k0-loader', 'fu-load', 'fu-starve', 'fu-fair']
    return base.run_guarded(q, suite)


if __name__ == '__main__':
    sys.exit(main())
