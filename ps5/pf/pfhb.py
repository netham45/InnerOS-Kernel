#!/usr/bin/env python3
"""Read the pf window-boundary heartbeat out of a collector main stream (logs-<port>.log) and show the order in which the layers stopped.

Two writers, both straight into the main stream around every pf window (from 100 ms before to 150 ms after the open; every ms from 2 ms before to
30 ms after):

  pf core hb  core/target/ps5/ps5_pf.c pf_hb: w window, o us from the window open, k sequence, pfm core pf mask (rec=1 prof=2 coord=4 hostwait=8),
              cs=<coordinator step>/<steps>, ss=<sampler scans>/<stage>/<idx>/<n>/<tdfind age us>, t=<endpoint tid being looked up>, tsc, then the
              kernel locks as name=<word>><owner tid.td_state.oncpu> (sp = pid of the looked-up thread's process; pm its proc mutex, bm the BigApp proc
              mutex, th tidhash_lock (>R<n> = n readers), am the A53MM mutex, ao the a53mm_context.current_owner pid, at the A53MM wait TSC word,
              gb the gbase VM lock).
  pf fe hb    common/ps5log/pf.c: w, o, k, src (pf sources | enabled layers << 4), g=head/tail of the gpud ring, c= the same for comp, ag/kk = RADV_AGC /
              RADV_KICK records seen in windows (stamped submissions handed to the kernel / kicks that returned), aw producers inside append, tsc.

The core lines reach the stream twice (the frontend polls the core ring every ms around a window and the 50 ms follower forwards the same text again);
they are folded by (writer, k).  `last` shows what each writer last reported before the stream ended: a writer whose k stops first stopped first.

usage: pfhb.py LOG [--from-byte N] [--to-byte N] [--last N] [--window W]
"""
import argparse
import re
import sys

LINE = re.compile(rb'^\[(\d+) ms\] [\w-]+: pf (core|fe) hb (.*)$')
STAGES = {0: 'idle', 1: 'cpu-runstate', 2: 'ep-copy', 3: 'tdfind', 4: 'proc-locked', 5: 'scan-done'}
COORD = {0: 'none', 1: 'armed', 2: 'woke', 3: 'task-snap', 4: 'mem-window', 5: 'window-end', 6: 'end-snap', 7: 'closed'}


def fields(text):
    return dict(re.findall(r'(\w+)=(\S+)', text))


def read(path, lo=0, hi=None):
    seen = set()
    rows = []
    with open(path, 'rb') as f:
        f.seek(lo)
        data = f.read(None if hi is None else hi - lo)
    for line in data.split(b'\n'):
        m = LINE.match(line)
        if not m:
            continue
        writer, f = m.group(2).decode(), fields(m.group(3).decode('latin-1'))
        if 'k' not in f or 'w' not in f:
            continue
        key = (writer, int(f['k']))
        if key in seen:
            continue
        seen.add(key)
        rows.append((int(m.group(1)), writer, f))
    return rows


def describe(writer, f):
    if writer == 'fe':
        return (f"fe   o={int(f['o']):>9}us k={f['k']:>7} g={f['g']} c={f['c']} ag={f['ag']} kk={f['kk']} in-kernel={int(f['ag']) - int(f['kk'])} aw={f['aw']}")
    cs, ss = f['cs'].split('/'), f['ss'].split('/')
    owners = ' '.join(f'{k}={f[k]}' for k in ('sp', 'pm', 'bm', 'th', 'am', 'ao', 'gb') if k in f)
    flag = ''
    if ss[1] == '3' and int(ss[4]) > 1000:
        flag = f'  <-- sampler in tdfind for {ss[4]} us'
    return (f"core o={int(f['o']):>9}us k={f['k']:>7} coord={COORD.get(int(cs[0]), cs[0])}#{cs[1]} sampler={STAGES.get(int(ss[1]), ss[1])} "
            f"scans={ss[0]} ep={ss[2]}/{ss[3]} age={ss[4]}us t={f['t']} {owners}{flag}")


def main(argv):
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('log')
    ap.add_argument('--from-byte', type=int, default=0)
    ap.add_argument('--to-byte', type=int, default=None)
    ap.add_argument('--last', type=int, default=40, help='print the last N heartbeat lines (default 40)')
    ap.add_argument('--window', type=int, default=None, help='print every heartbeat line of this window instead')
    args = ap.parse_args(argv)
    rows = read(args.log, args.from_byte, args.to_byte)
    if not rows:
        print('no heartbeat lines', file=sys.stderr)
        return 1
    rows.sort(key=lambda r: (r[0], r[1] != 'fe', int(r[2]['k'])))
    shown = [r for r in rows if int(r[2]['w']) == args.window] if args.window is not None else rows[-args.last:]
    for prefix, writer, f in shown:
        print(f"[{prefix} ms] w={f['w']} {describe(writer, f)}")
    print('--- last heartbeat per writer (the writer with the older line stopped first)')
    for writer in ('core', 'fe'):
        mine = [r for r in rows if r[1] == writer]
        if mine:
            prefix, _, f = mine[-1]
            print(f"{writer:4s} last k={f['k']} at [{prefix} ms] w={f['w']} o={f['o']}us tsc={f['tsc']}")
    return 0


if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))
