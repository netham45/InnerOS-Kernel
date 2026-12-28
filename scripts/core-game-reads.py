#!/usr/bin/env python3
"""How fast one thread gets a game's 256 KiB pieces from the main disk, on the model of the console's disk, in the core VM (fixtures/game_reads.c, kernel/mm/read_early.c).

The disk (blk_bfs=1) takes the times Borderlands 4's reads had on the console: core/dev/dev_blk_model.inc.  The CPU sharing is the console's too, see scripts/core-first-use.py.

  gr-speed   pieces that follow each other, pieces from everywhere and the game's mix, by turns with reads that wait for the disk (as before) and reads that don't
  gr-crowd   eight readers beside more memory than there is, every word compared
  gr-safe    what a program may do with a buffer, a file and itself while a read is on its way
  gr-broken  the disk image is cut short: who uses what it read there gets SIGBUS, never wrong words

  python3 scripts/core-game-reads.py --slot N --tier 14 --smp 8 --ncpus 8 --ram-mib 1024 --blob build/<private>/lkl-core.bin --output artifacts/game-reads.jsonl
"""
import importlib.util
import os
from pathlib import Path
import sys

ROOT = Path(__file__).resolve().parents[1]
spec = importlib.util.spec_from_file_location('core_first_use_base', ROOT / 'scripts/core-first-use.py')
fu = importlib.util.module_from_spec(spec)
sys.modules['core_first_use_base'] = fu
spec.loader.exec_module(fu)
th, base, common = fu.th, fu.base, fu.common
common.C_FIXTURES = ('kmod_init', 'game_reads')

REPEATS = int(os.environ.get('GAME_READS_REPEATS', '2'))
PIECES = 400
ORDERS = ('next', 'apart', 'game')
DATA_MIB = (2 * REPEATS * len(ORDERS)) * PIECES // 4


class GameReads(fu.FirstUse):
    def __init__(self):
        super().__init__()
        common.Qualification.__init__(self, 'game-reads')

    def probe(self, label, event, *argv, seconds=300):
        mark = len(self.console_text)
        pid = self.spawn('gr-' + label, '/mnt/fixtures/game_reads-linux', event, *map(str, argv))
        row = self.long_wait('gr-' + label + '-wait', pid, seconds)
        got = [r for r in common.objects(self.console_text[mark:]) if r.get('fixture') == 'game_reads']
        self.check('gr-' + label, row.get('status') == 0 and got and got[-1].get('ok') is True and got[-1].get('event') == event, dict(row=row, got=got))
        return got[-1]


def suite(q):
    q.rule(2)
    q.probe('make', 'make', fu.DISK, DATA_MIB)

    def speed():
        first, got = 0, {}
        for n in range(REPEATS):
            for order in ORDERS:
                for early in (0, 1) if n % 2 == 0 else (1, 0):
                    q.probe(f'{order}-{n}-early-{early}', 'early', early)
                    r = q.probe(f'{order}-{n}-{early}', 'run', order, PIECES, first, 32)
                    first += PIECES
                    q.emit(dict(kind='game-reads', order=order, early=early, result=r))
                    got.setdefault((order, early), []).append(r['mb_per_s'])
        for order in ORDERS:
            before, after = (sum(got[order, early]) / REPEATS for early in (0, 1))
            q.check(f'gr-speed-{order}', after > before * 1.5, dict(before=before, after=after))
    q.gate('gr-speed', speed)
    q.probe('early', 'early', 1)
    q.gate('gr-crowd', lambda: q.probe('crowd', 'crowd', 30, 700))
    q.gate('gr-safe', lambda: q.probe('safe', 'safe'))
    bad = [line for line in q.logs('gr-log').splitlines() if th.BAD_KERNEL.search(line)]
    q.check('gr-kernel-log-clean', not bad, bad[:12])

    def broken():                                       # last: the file system does not survive it
        q.run('gr-cut-disk', f'truncate -s {DATA_MIB // 2}m {q.work}/data.img')
        q.probe('broken', 'broken')
    q.gate('gr-broken', broken)


def main():
    th.DATA_MIB = DATA_MIB + DATA_MIB // 8 + 128
    th.SWAP_MIB = 512
    if '--cmdline' not in sys.argv:
        sys.argv += ['--cmdline', 'loglevel=7 blk_bfs=1 blk_bfs_block_us=260 blk_bfs_next_us=70 blk_bfs_map_shift=33']
    q = GameReads()
    q.args_extra = dict(pagecache_cycles=0, k0_cycles=0)
    q.planned = ['k0-loader', 'gr-speed', 'gr-crowd', 'gr-safe', 'gr-broken']
    return base.run_guarded(q, suite)


if __name__ == '__main__':
    sys.exit(main())
