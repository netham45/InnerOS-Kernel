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
       pfhb.py --gasp gasp-9535.log [--last N]

The second form reads the UDP last-gasp file the collector writes (ps5/gasp_collector.py, console side ps5_wayland common/ps5log/gasp.c): `pf core hb` every 50 ms and
`pf core vit` every 100 ms the whole time (not just around windows), `fe` (frontend producers) every 100 ms, `hw` (core clocks, CPU/SoC temperature) every second.  It
names the source whose datagrams ended first, prints the vitals rates (disk reads/writes/flushes, syscalls, faults, mapper installs, GPU requests, sound, net)
of the last datagrams, and lists the counters that were moving and then went flat before the stream ended.  `pf core vit` counters are cumulative since the core
loaded: blk=r<ops>/<KiB>,w<ops>/<KiB>,f<flushes>,e<errors>,x<last errno>,t<workers> net=tx,l vec=s<syscalls>,f<faults>,x,se,sk,tk,de
mm=a<attached>,rw,ro,u<unmaps>,p<protects>,e,sh<shortage> pt=f<free>,m<min>,r<refused> gpu=q<requests>,e,c<ctx created>,d,l<live>,io,fs,fd,fp,b,sf<frames>
snd=tx,e.

The core hb line carries `gg=<pt_free>/<pt_min>/<pt_refused>/<mm_shortage>/<gpu_ctx_live>/<gpu_fences_pending>/<net_live>/<blk_workers>` (ps5_gauge_format,
core/target/ps5/ps5_vitals_fmt.c): the same eight state gauges the INFRA_GAUGE pf record carries at window open and close, so the last 1 ms lines before a death
show the pt pool, mapper shortage, GPU contexts/fences, live sockets and blk workers.
"""
import argparse
import re
import sys

from pf_analyze import GAUGE_SETS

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


def parse_gauge(text):
    """The `gg=` tail of `pf core hb` (pt_free/pt_min/pt_refused/mm_shortage/gpu_ctx_live/gpu_fences_pending/net_live/blk_workers) -> {name: int}, or None."""
    names = [n for s in GAUGE_SETS for n in s]
    parts = text.split('/') if text else []
    if len(parts) != len(names) or not all(p.isdigit() for p in parts):
        return None
    return dict(zip(names, map(int, parts)))


def describe(writer, f):
    if writer == 'fe':
        return (f"fe   o={int(f['o']):>9}us k={f['k']:>7} g={f['g']} c={f['c']} ag={f['ag']} kk={f['kk']} in-kernel={int(f['ag']) - int(f['kk'])} aw={f['aw']}")
    if 'nowin' in f:                               # pf=gasp without a coordinator: no window, coordinator or sampler fields
        owners = ' '.join(f'{k}={f[k]}' for k in ('sp', 'pm', 'bm', 'th', 'am', 'ao', 'gb') if k in f)
        gauge = ' '.join(f'{k}={v}' for k, v in (parse_gauge(f.get('gg')) or {}).items())
        return f"core nowin k={f['k']:>7} pfm={f['pfm']} {owners}" + (f' gauges: {gauge}' if gauge else '')
    cs, ss = f['cs'].split('/'), f['ss'].split('/')
    owners = ' '.join(f'{k}={f[k]}' for k in ('sp', 'pm', 'bm', 'th', 'am', 'ao', 'gb') if k in f)
    flag = ''
    if ss[1] == '3' and int(ss[4]) > 1000:
        flag = f'  <-- sampler in tdfind for {ss[4]} us'
    gauge = ' '.join(f'{k}={v}' for k, v in (parse_gauge(f.get('gg')) or {}).items())
    return (f"core o={int(f['o']):>9}us k={f['k']:>7} coord={COORD.get(int(cs[0]), cs[0])}#{cs[1]} sampler={STAGES.get(int(ss[1]), ss[1])} "
            f"scans={ss[0]} ep={ss[2]}/{ss[3]} age={ss[4]}us t={f['t']} {owners}{flag}" + (f' gauges: {gauge}' if gauge else ''))


GASP = re.compile(r'^(\d+\.\d+) gasp src=(\w+) k=(\d+) up=(\d+) (.*)$')
VIT_GROUPS = ('blk', 'net', 'vec', 'mm', 'pt', 'gpu', 'win', 'ram', 'shm', 'snd')
# Counters whose rate going to zero while the console was busy is worth naming: (group, key, label).
WATCH = (('blk', 'r', 'disk reads'), ('blk', 'w', 'disk writes'), ('blk', 'f', 'disk flushes'), ('vec', 's', 'guest syscalls'), ('vec', 'f', 'guest page faults'),
         ('mm', 'rw', 'mapper rw installs'), ('mm', 'u', 'mapper unmaps'), ('gpu', 'q', 'gpu requests'), ('gpu', 'fd', 'gpu fences done'), ('gpu', 'sf', 'scanout frames'),
         ('win', 'i', 'window imports'), ('ram', 'mp', 'ram exports'), ('shm', 'm', 'kernel_map maps'), ('snd', 'tx', 'sound buffers'), ('net', 'tx', 'net packets'))


def read_gasp(path):
    """Datagram rows of a collector gasp file (ps5/gasp_collector.py): dicts with t (PC receive time), src, k (global sequence), up (console ms), text."""
    rows = []
    with open(path, 'r', errors='replace') as f:
        for line in f:
            m = GASP.match(line.rstrip('\n'))
            if m:
                rows.append(dict(t=float(m.group(1)), src=m.group(2), k=int(m.group(3)), up=int(m.group(4)), text=m.group(5)))
    return rows


def parse_vit(text):
    """`pf core vit` line -> dict: k, tsc, dt (us since the previous line) and per group a dict of counters (`r12/34` -> r=12, r2=34)."""
    f = fields(text)
    if 'k' not in f or 'blk' not in f:
        return None
    out = {'k': int(f['k']), 'tsc': int(f['tsc']), 'dt': int(f['dt'])}
    for group in VIT_GROUPS:
        d = {}
        for part in f.get(group, '').split(','):
            m = re.fullmatch(r'([a-z]+?)(\d+)(?:/(\d+))?', part)
            if m:
                d[m.group(1)] = int(m.group(2))
                if m.group(3):
                    d[m.group(1) + '2'] = int(m.group(3))
        out[group] = d
    return out


def parse_mt(text):
    """`pf core mt` line (core/target/ps5/ps5_hwdiag_fmt.c ps5_mt_format) -> dict: k, tsc, cpu, op, step, pa, bytes, old, new (ints) and oldt/newt (PAT memory-type names)."""
    f = fields(text)
    if text.startswith('pf core mt ') and all(x in f for x in ('k', 'tsc', 'cpu', 'op', 'step', 'pa', 'bytes', 'old', 'new', 'oldt', 'newt')):
        out = {x: f[x] for x in ('op', 'step', 'oldt', 'newt')}
        out.update({x: int(f[x]) for x in ('k', 'tsc', 'cpu')})
        out.update({x: int(f[x], 16) for x in ('pa', 'bytes', 'old', 'new')})
        return out
    return None


def vit_rates(prev, cur):
    """Per-second rates of the watched counters between two vitals rows (None when the interval is unusable)."""
    dt = cur['dt'] if cur['dt'] > 0 else None
    if not dt:
        return None
    return {label: (cur[g].get(key, 0) - prev[g].get(key, 0)) * 1e6 / dt for g, key, label in WATCH}


def segments(rows):
    """Split receive-ordered datagram rows into sessions (one compositor process, so at most one console boot): a new one starts when the global sequence `k` or the console clock `up` goes backwards."""
    out, cur = [], []
    for r in sorted(rows, key=lambda r: r['t']):
        if cur and (r['k'] < cur[-1]['k'] or r['up'] + 1000 < cur[-1]['up']):
            out.append(cur)
            cur = []
        cur.append(r)
    if cur:
        out.append(cur)
    return out


def gasp_report(rows, last, out=sys.stdout, segment=None):
    """Print the tail of the gasp stream: which source went quiet first, the vitals rates before the end, and the counters that stopped while the console was busy.
    The file spans sessions (a compositor start restarts `k`); `segment` picks one (negative counts from the end).  Default: the last session that ENDED (the one before
    the session that is up now), or the only one."""
    if not rows:
        print('no gasp datagrams', file=out)
        return 1
    segs = segments(rows)
    pick = segment if segment is not None else (-2 if len(segs) > 1 else -1)
    if len(segs) > 1:
        print(f"{len(segs)} sessions in the file; reporting #{pick % len(segs)} (of 0..{len(segs) - 1}); use --segment to choose", file=out)
    rows = sorted(segs[pick], key=lambda r: (r['t'], r['k']))
    end = rows[-1]['t']
    ks = sorted({r['k'] for r in rows})
    lost = (ks[-1] - ks[0] + 1) - len(ks)
    print(f"{len(rows)} datagrams over {rows[-1]['t'] - rows[0]['t']:.1f} s, k {ks[0]}..{ks[-1]} ({lost} missing), last at {end:.3f} (PC clock), "
          f"console up={rows[-1]['up']} ms", file=out)
    print('--- last datagram per source (the source with the older datagram went quiet first)', file=out)
    for src in sorted({r['src'] for r in rows}):
        mine = [r for r in rows if r['src'] == src]
        print(f"{src:5s} last k={mine[-1]['k']:>9} up={mine[-1]['up']} at {(mine[-1]['t'] - end) * 1000:+9.1f} ms", file=out)
    crash = [r for r in rows if r['src'] == 'core' and r['text'].startswith('pf core crash ')]
    if crash:
        print(f"--- CRASH: {len(crash)} `pf core crash` datagrams from the heartbeat thread's detector (first at {(crash[0]['t'] - end) * 1000:+.1f} ms before the last datagram)", file=out)
        for r in crash[:60]:
            print(f"{(r['t'] - end) * 1000:+10.1f} {r['text'][14:300]}", file=out)
    else:
        print('--- no `pf core crash` datagram: the detector (panicstr, dump-owner word, Sony crash record) saw nothing before the stream ended', file=out)
    mts = [(r, parse_mt(r['text'])) for r in rows if r['src'] == 'core' and r['text'].startswith('pf core mt ')]
    mts = [(r, m) for r, m in mts if m]
    if mts:
        print(f"--- memory-type changes (`pf core mt`): {len(mts)} steps; the last step before the stream ended shows how far the operation got", file=out)
        for r, m in mts[-24:]:
            print(f"{(r['t'] - end) * 1000:+10.1f} cpu{m['cpu']} {m['op']}:{m['step']} pa={m['pa']:#x}+{m['bytes']:#x} {m['oldt']}->{m['newt']} entry {m['old']:#x}->{m['new']:#x}", file=out)
    vits = []            # (receive time, parsed vitals) in order
    vit_prev = {}        # id(row) -> the vitals row before it
    for r in rows:
        if r['src'] == 'core' and r['text'].startswith('pf core vit '):
            v = parse_vit(r['text'])
            if v:
                vit_prev[id(r)] = (vits[-1][1], v) if vits else None
                vits.append((r['t'], v))
    print(f'--- last {last} datagrams (ms relative to the final one)', file=out)
    for r in rows[-last:]:
        text = r['text']
        if r['src'] == 'core' and text.startswith('pf core hb '):
            try:
                text = describe('core', fields(text))
            except (KeyError, ValueError, IndexError):
                pass
        elif id(r) in vit_prev and vit_prev[id(r)]:
            prev, cur = vit_prev[id(r)]
            rates = vit_rates(prev, cur)
            if rates:
                text = 'vit ' + ' '.join(f"{label.replace(' ', '_')}={val:.0f}/s" for label, val in rates.items() if val) + \
                    f" pt_free={cur['pt'].get('f')} pt_min={cur['pt'].get('m')} blk_err={cur['blk'].get('e')}"
        print(f"{(r['t'] - end) * 1000:+10.1f} {r['src']:4s} k={r['k']:>9} {text[:300]}", file=out)
    if len(vits) >= 3:
        print('--- counters that stopped (advanced earlier in the last 5 s, flat since)', file=out)
        tail = [(t, v) for t, v in vits if t >= vits[-1][0] - 5.0]
        found = False
        for g, key, label in WATCH:
            moved = [t for (t0, a), (t, b) in zip(tail, tail[1:]) if b[g].get(key, 0) != a[g].get(key, 0)]
            if not moved or moved[-1] >= tail[-1][0] - 0.1:
                continue
            found = True
            print(f"{label:20s} last advanced {(moved[-1] - tail[-1][0]) * 1000:+9.1f} ms before the last vitals line", file=out)
        if not found:
            print('none: every counter that moved in the last 5 s was still moving at the end', file=out)
    hw = [r for r in rows if r['src'] == 'hw']
    if hw:
        print(f"--- last hw: {hw[-1]['text']} at {(hw[-1]['t'] - end) * 1000:+.0f} ms", file=out)
    return 0


def main(argv):
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('log', nargs='?')
    ap.add_argument('--from-byte', type=int, default=0)
    ap.add_argument('--to-byte', type=int, default=None)
    ap.add_argument('--last', type=int, default=40, help='print the last N heartbeat lines (default 40)')
    ap.add_argument('--window', type=int, default=None, help='print every heartbeat line of this window instead')
    ap.add_argument('--gasp', metavar='FILE', default=None, help='report the tail of a gasp-9535.log (UDP last-gasp datagrams) instead')
    ap.add_argument('--segment', type=int, default=None, help='with --gasp: which session of the file (negative from the end; default the last one that ended)')
    args = ap.parse_args(argv)
    if args.gasp:
        return gasp_report(read_gasp(args.gasp), args.last, segment=args.segment)
    if not args.log:
        ap.error('LOG or --gasp FILE required')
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
