"""Whole-session overview: every panel on one guest-time axis, one SVG per session or view-spec interval.

    run(spec, root, outdir) -> ['overview.svg']

Panels, top to bottom:
  1. frame series   scanout frames (gpu sc window), VideoOut flips, kwin DRM_ATOMIC per window, gpipe frames,
                    one named line each on a common fps axis, a presence lane per series, and bands where the
                    DRM_ATOMIC count stays zero across consecutive sampled windows ("frame gap")
  2. CPU heat strip top-N processes by THR_CPU, columns are sampled windows, colour = CPU ms per window (embedded PNG)
  3. subsystems     small multiples: lease, projection ops, gpu queue/fence latency, gpud venus ring and lanes,
                    blk, network, memory/PSI, jbd2
  4. events         one lane per event class
  5. coverage       window state per layer, lap notices, record drop share

Gaps are hatched ("no data"), never drawn as zero.  A layer or feature the capability matrix says was not
captured is labelled "not recorded".  Record-derived traces use only windows whose state for that layer is
`complete`; the windows are 125 ms samples every ~4 s, so every record-derived value is a sample, not a total.
"""

import math
import os
from collections import defaultdict

from . import syscall_names, viewspec
from .aggregate import NS, NOISE_CLASSES, STATE_COMPLETE, Agg, SeriesSet, clip_pieces
from .store import Store
from .svg import PALETTE, Svg, colormap, nice_step, png_rgba

WIDTH = 1800
LEFT = 268
RIGHT = 74
PW = WIDTH - LEFT - RIGHT
ROW_H = 40
ROW_GAP = 5

STATE_COLORS = {'complete': '#3a9a4a', 'partial-live': '#e0c030', 'partial-lap': '#e8872b',
                'partial-unexplained': '#c8312b'}
CLASS_COLORS = {'crash': '#b00020', 'gpuhang': '#b00020', 'watchdog': '#b00020', 'irq-stuck': '#d4531a',
                'wakewd': '#d98a00', 'lease-long': '#8a5cc2', 'frame-stall': '#c2185b', 'panicdiag': '#b00020',
                'host-error': '#b00020', 'hosterr-map': '#b00020',
                'renderer-error': '#c2185b', 'lap': '#e8872b', 'launch': '#1565c0', 'session-end': '#000000',
                'journal': '#9aa0a6', 'kernel': '#6b7280', 'compositor': '#00838f', 'core': '#00695c',
                'ingest': '#455a64', 'manager': '#455a64', 'source': '#455a64'}
CLASS_ORDER = ('crash', 'gpuhang', 'watchdog', 'panicdiag', 'host-error', 'hosterr-map', 'irq-stuck', 'wakewd', 'lease-long', 'frame-stall',
               'renderer-error', 'lap', 'launch', 'session-end', 'kernel', 'journal')


# ------------------------------------------------------------------------------------------------------------------
# piece builders: a piece is (ta_ns, tb_ns, value); value None = measured but undefined (no line, no hatch)

def _cluster(items, eps):
    """Group (t, ...) items whose t chain within eps; yields lists."""
    items = sorted(items, key=lambda x: x[0])
    cur = []
    for it in items:
        if cur and it[0] - cur[-1][0] > eps:
            yield cur
            cur = []
        cur.append(it)
    if cur:
        yield cur


def _combine(vals, how):
    if how == 'max':
        return max(vals)
    if how == 'mean':
        return sum(vals) / len(vals)
    return sum(vals)


def gauge_pieces(S, sids, how='sum', scale=1.0, eps=int(0.8 * NS)):
    if len(sids) == 1:
        ts, vs = S.points(sids[0])
        return [(t, t, v * scale) for t, v in zip(ts, vs)]
    items = [(t, v) for sid in sids for t, v in zip(*S.points(sid))]
    return [(g[0][0], g[0][0], _combine([v for _, v in g], how) * scale) for g in _cluster(items, eps)]


def rate_pieces(S, sids, scale=1.0, how='sum', eps=int(0.8 * NS)):
    """Counter deltas per second between consecutive prints; resets break the line."""
    per = []
    for sid in sids:
        ts, vs = S.points(sid)
        out = []
        for i in range(1, len(ts)):
            dt = ts[i] - ts[i - 1]
            dv = vs[i] - vs[i - 1]
            if dt > 0 and dv >= 0:
                out.append((ts[i - 1], ts[i], dv * NS / dt * scale))
        per.append(out)
    if len(per) == 1:
        return per[0]
    items = [(p[1], p) for out in per for p in out]
    return [(min(p[0] for _, p in g), g[0][0], _combine([p[2] for _, p in g], how)) for g in _cluster(items, eps)]


def ratio_pieces(S, num_family, num_field, den_field, scale=1.0, eps=int(0.8 * NS)):
    """max over keys of num/den (same print)."""
    items = []
    for key in S.keys(num_family, num_field):
        n = S.find(num_family, num_field, key)
        d = S.find(num_family, den_field, key)
        if not n or not d:
            continue
        tn, vn = S.points(n[0])
        td, vd = S.points(d[0])
        dd = dict(zip(td, vd))
        for t, v in zip(tn, vn):
            den = dd.get(t)
            if den:
                items.append((t, v / den * scale))
    return [(g[0][0], g[0][0], max(v for _, v in g)) for g in _cluster(items, eps)]


HEAP_HOLE = 6 * NS            # the heap record set is taken every 2 s; a longer silence is a hole, not a zero
MIB = 1.0 / (1 << 20)
GIB = 1.0 / (1 << 30)
HEAP_RANKS = 6


def rank_pieces(point_lists, rank, scale=1.0, eps=int(0.8 * NS)):
    """The rank-th largest (0 = largest) of several (t, v) series at each sample time; samples within eps are one set."""
    out = []
    for g in _cluster([(t, v) for pts in point_lists for t, v in pts], eps):
        vals = sorted((v for _, v in g), reverse=True)
        if rank < len(vals):
            out.append((g[0][0], g[0][0], vals[rank] * scale))
    return out


def top_id_pieces(point_lists_by_id, eps=int(0.8 * NS)):
    """Id of the largest series at each sample time."""
    out = []
    for g in _cluster([(t, v, i) for i, pts in point_lists_by_id.items() for t, v in pts], eps):
        best = max(g, key=lambda x: x[1])
        out.append((g[0][0], g[0][0], float(best[2])))
    return out


def host_heap_rows(agg, S, s_gauge):
    """The host heap accounting (InnerOS-Frontend common/census): pf HEAP_* records when the session has them, else the text lines
    (`fe: heap`, `heap:`, `heap-owner:`, ...): live heap, by owner (the Venus/virgl context a thread works for), by module (library) and by thread."""
    h = getattr(agg, 'heap', None) or {}
    rec = bool(h.get('total'))
    rows = []

    def rec_line(name, points, idx, scale):
        return Trace(name, lambda c, points=points, idx=idx, scale=scale: [(p[0], p[0], p[idx] * scale) for p in points],
                     hole=HEAP_HOLE, layer='comp')

    def text_ranks(family, label, rank_from):
        sids = S.find_all(family, ['live'])
        return [Trace(f'{label} #{r + 1}', lambda c, sids=sids, r=r: rank_pieces([list(zip(*c.S.points(s))) for s in sids], r, MIB),
                      hole='series', layer=None, needs=sids) for r in range(rank_from)] if sids else []

    if rec:
        tot = h['total']
        rows.append(Row('host heap: live / peak / libc in-use (pf HEAP_TOTAL)', 'GiB',
                        [rec_line('census live', tot, 1, GIB), rec_line('census peak', tot, 2, GIB), rec_line('libc in-use', tot, 3, GIB)]))
    elif S.find('fe: heap', 'live') or S.find('heap:', 'live'):
        rows.append(Row('host heap: live / peak / libc in-use (text)', 'GiB',
                        [s_gauge('census live (5 s beacon)', 'fe: heap', ['live'], GIB), s_gauge('census peak', 'fe: heap', ['peak'], GIB),
                         s_gauge('census live (15 s sample)', 'heap:', ['live'], GIB), s_gauge('libc in-use', 'heap:', ['libc_inuse'], GIB)]))
    else:
        return rows
    if rec and h['owner']:
        owners = {i: [(p[0], p[1]) for p in pts] for i, pts in h['owner'].items()}
        rows.append(Row('host heap by owner (context): largest six', 'MiB',
                        [Trace(f'owner #{r + 1}', lambda c, owners=owners, r=r: rank_pieces(list(owners.values()), r, MIB), hole=HEAP_HOLE, layer='comp')
                         for r in range(HEAP_RANKS)]))
        rows.append(Row('host heap: context id of the largest owner (0 = process)', 'ctx id',
                        [Trace('largest owner', lambda c, owners=owners: top_id_pieces(owners), hole=HEAP_HOLE, layer='comp')]))
    elif S.find_all('heap-owner:', ['live']):
        rows.append(Row('host heap by owner (context): largest six (text)', 'MiB', text_ranks('heap-owner:', 'owner', HEAP_RANKS)))
    if rec and h['module']:
        mods = sorted(h['module'].items(), key=lambda kv: -max(p[1] for p in kv[1]))[:8]
        rows.append(Row('host heap by module (library / executable)', 'MiB',
                        [rec_line(h['name'].get(i, f'module {i}'), [(p[0], p[1]) for p in pts], 1, MIB) for i, pts in mods]))
    elif S.keys('heap-module:', 'live'):
        rows.append(Row('host heap by module (library / executable) (text)', 'MiB',
                        [s_gauge(k, 'heap-module:', ['live'], MIB, key=k) for k in S.keys('heap-module:', 'live')[:8]]))
    if rec and h['thread']:
        threads = {i: [(p[0], p[1]) for p in pts] for i, pts in h['thread'].items()}
        rows.append(Row('host heap by thread: largest six', 'MiB',
                        [Trace(f'thread #{r + 1}', lambda c, threads=threads, r=r: rank_pieces(list(threads.values()), r, MIB), hole=HEAP_HOLE,
                               layer='comp') for r in range(HEAP_RANKS)]))
    elif S.find_all('heap-thread:', ['live']):
        rows.append(Row('host heap by thread: largest six (text)', 'MiB', text_ranks('heap-thread:', 'thread', HEAP_RANKS)))
    if S.find('heap-big:', 'mapped'):
        rows.append(Row('host heap: large blocks in direct memory (mapped / live / peak)', 'MiB',
                        [s_gauge('mapped', 'heap-big:', ['mapped'], MIB), s_gauge('live', 'heap-big:', ['live'], MIB),
                         s_gauge('live peak', 'heap-big:', ['live_peak'], MIB)]))
    return rows


def interval_pieces(S, frame_sids, ms_sids):
    """Frames per second for lines whose window length is the matching `ms` print (same print time).

    The 'gpu sc window frames' line carries no `ms`; its window ends at the previous frames line (the dump
    cadence), unless a gpipe `ms` printed with it gives the length.  Used for both frame series."""
    ft, fv = S.points(frame_sids[0])
    mt, mv = ([], [])
    if ms_sids:
        mt, mv = S.points(ms_sids[0])
    ms_at = {}
    for t, v in zip(mt, mv):
        if v > 0:
            ms_at[t // (NS // 2)] = v
    out = []
    prev_t = None
    for t, v in zip(ft, fv):
        ms = ms_at.get(t // (NS // 2)) or ms_at.get(t // (NS // 2) - 1)
        if ms:
            out.append((t - int(ms * 1e6), t, v * 1000.0 / ms))
        elif prev_t is not None and 0 < t - prev_t <= 24 * NS:
            out.append((prev_t, t, v * NS / (t - prev_t)))
        prev_t = t
    return out


def window_pieces(agg, layer, fn, per_second=False):
    """(t0, t1, fn(w)) for every usable window of `layer`; fn returns None when undefined."""
    out = []
    for w in agg.windows:
        if layer not in w['layers'] or not agg.usable(w['win'], layer):
            continue
        v = fn(w)
        if v is not None and per_second:
            v = v * NS / (w['t1'] - w['t0'])
        out.append((w['t0'], w['t1'], v))
    return out


# ------------------------------------------------------------------------------------------------------------------
# the catalogue

class Trace:
    def __init__(self, name, build, hole='series', layer=None, needs=()):
        self.name = name
        self.build = build            # callable(ctx) -> pieces
        self.hole = hole              # 'series' | 'window' | 'none' | int ns
        self.layer = layer            # capability the trace needs ('core', 'gpud', 'comp', 'venus')
        self.needs = tuple(needs)     # series ids to preload


class Row:
    def __init__(self, label, unit, traces, fixed_max=None, note=''):
        self.label, self.unit, self.traces = label, unit, traces
        self.fixed_max = fixed_max
        self.note = note


def _S(ctx, family, field, key=None):
    return ctx.S.find(family, field, key)


SYSPROF = 'ps5: sysprof '
SYSPROF_STAGES = (('acq', 'stage'), ('bind', 'stage'), ('import', 'stage'), ('prebody', 'stage'), ('body', 'stage2'), ('export', 'stage2'), ('unbind', 'stage2'), ('release', 'stage2'))
SYSPROF_HEAVY = (0, 1, 7, 9, 11, 16, 17, 18, 24, 35, 46, 47, 202, 228, 230, 232, 233, 257, 271, 281, 293, 479)   # the syscalls that usually dominate; each is drawn only when the session has it
SYSPROF_RANKS = 3
US = 1e6


def sysprof_rows(S, s_gauge):
    """The always-on per-syscall stage profile (`ps5: sysprof`, core ps5_prof.c dump_sysprof; kernel asm/sysprof.h) and the real-time lend cost (`ps5: pri ceiling cycles`): where the transport
    time of a guest syscall goes, per window.  Stage means are TSC cycles per call converted to us; nr=480 is every syscall together, 479 every number above 478.  acq includes the lend (680), release the
    unlend, lkl_sched_park and the lease put; transport = bind + import + prebody + export + unbind + release (everything of the call except the lease wait and the Linux body); the bind split shows
    switch_to_host_task and what surrounds it; wall = the vec span of the call (so wall minus acq and the stages is the trap and vec pre/post); p50 / p99 are the upper bounds of their histogram bucket
    (a power of two of cycles), so they read up to 2x high."""
    rows = []
    if S.find(SYSPROF + 'tail', 'transport', 'nr=480'):
        rows.append(Row('syscall stages, all calls (mean per call)', 'us', [s_gauge(st, SYSPROF + fam, [st], US, key='nr=480') for st, fam in SYSPROF_STAGES]))
        rows.append(Row('syscall bind stage split, all calls (mean per call)', 'us',
                        [s_gauge('switch_to_host_task', SYSPROF + 'bind', ['sw'], US, key='nr=480'), s_gauge('after the switch', SYSPROF + 'bind', ['post'], US, key='nr=480'),
                         s_gauge('before the switch', SYSPROF + 'bind', ['pre'], US, key='nr=480'), s_gauge('  of it: tail of lkl_cpu_get', SYSPROF + 'bind', ['get'], US, key='nr=480'),
                         s_gauge('  of it: hint / entry checks', SYSPROF + 'bind', ['beg'], US, key='nr=480')]))
        rows.append(Row('syscall release split, all calls (mean per call)', 'us',
                        [s_gauge('release', SYSPROF + 'stage2', ['release'], US, key='nr=480'), s_gauge('  of it: park', SYSPROF + 'stage2', ['park'], US, key='nr=480'),
                         s_gauge('  of it: lease put + unlend', SYSPROF + 'stage2', ['put'], US, key='nr=480')]))
        rows.append(Row('syscall transport per call, all calls', 'us', [s_gauge(f, SYSPROF + 'tail', [f], US, key='nr=480') for f in ('transport', 'wall', 'p50', 'p99')]))
        rows.append(Row('syscalls counted per window', 'calls', [s_gauge('calls', SYSPROF + 'window', ['calls'])]))
        present = set(S.keys(SYSPROF + 'tail', 'transport'))
        heavy = [nr for nr in SYSPROF_HEAVY if f'nr={nr}' in present]
        if heavy:
            rows.append(Row('transport per call by syscall', 'us',
                            [s_gauge(syscall_names.name(nr), SYSPROF + 'tail', ['transport'], US, key=f'nr={nr}') for nr in heavy]))
            rows.append(Row('share of all transport by syscall', '%',
                            [s_gauge(syscall_names.name(nr), SYSPROF + 'call', ['share'], 0.1, key=f'nr={nr}') for nr in heavy]))
        keys = [k for k in S.keys(SYSPROF + 'call', 'share') if k != 'nr=480']
        sids = [s for k in keys for s in S.find(SYSPROF + 'call', 'share', k)]
        if sids:
            rows.append(Row('share of all transport: largest three syscalls', '%',
                            [Trace(f'#{r + 1}', lambda c, sids=sids, r=r: rank_pieces([list(zip(*c.S.points(s))) for s in sids], r, 0.1), 'series', None, sids)
                             for r in range(SYSPROF_RANKS)]))
            rows.append(Row('syscall number of the largest transport share', 'nr',
                            [Trace('largest', lambda c, keys=keys: top_id_pieces({int(k[3:]): list(zip(*c.S.points(S.find(SYSPROF + 'call', 'share', k)[0]))) for k in keys}),
                                   'series', None, sids)]))
    if S.find('ps5: pri ceiling cycles', 'lock_avg'):
        rows.append(Row('real-time lend: thread-locked decision / end (mean)', 'us',
                        [s_gauge('lend decision', 'ps5: pri ceiling cycles', ['lock_avg'], US), s_gauge('lend end', 'ps5: pri ceiling cycles', ['end_avg'], US)]))
        rows.append(Row('real-time lend: thread-locked decision / end (max)', 'us',
                        [s_gauge('lend decision', 'ps5: pri ceiling cycles', ['lock_max'], US), s_gauge('lend end', 'ps5: pri ceiling cycles', ['end_max'], US)]))
    return rows


def catalogue(ctx):
    """[(group title, [Row])] built from the session's series table; builders run after the points are loaded."""
    S, agg = ctx.S, ctx.agg
    rows = []

    def s_rate(name, family, fields, scale=1.0, key=None, layer=None, how='sum'):
        sids = S.find_all(family, fields, key)
        return Trace(name, lambda c, sids=sids, scale=scale, how=how: rate_pieces(c.S, sids, scale, how)
                     if sids else [], hole='series', layer=layer, needs=sids)

    def s_gauge(name, family, fields, scale=1.0, key=None, how='sum', layer=None):
        sids = S.find_all(family, fields, key)
        return Trace(name, lambda c, sids=sids, scale=scale, how=how: gauge_pieces(c.S, sids, how, scale)
                     if sids else [], hole='series', layer=layer, needs=sids)

    def w_trace(name, layer, fn, per_second=False):
        return Trace(name, lambda c, layer=layer, fn=fn, ps=per_second: window_pieces(c.agg, layer, fn, ps),
                     hole='window', layer=layer)

    def cnt(layer, kind):
        li = ('core', 'gpud', 'comp').index(layer)
        k = agg.kind_ids.get((li, kind))
        return (lambda w: agg.cnt.get((w['win'], li, k), 0)) if k is not None else (lambda w: None)

    def dsum(layer, kind):
        li = ('core', 'gpud', 'comp').index(layer)
        k = agg.kind_ids.get((li, kind))
        return (lambda w: agg.dsum.get((w['win'], li, k), 0)) if k is not None else (lambda w: None)

    def mean_ms(layer, kind):
        c, d = cnt(layer, kind), dsum(layer, kind)

        def f(w):
            n = c(w)
            return None if not n else d(w) / n / 1e6
        return f

    def span_frac(layer, kind, pct=True):
        d = dsum(layer, kind)

        def f(w):
            v = d(w)
            return None if v is None else v / (w['t1'] - w['t0']) * (100.0 if pct else 1.0)
        return f

    cyc_pct = 100.0
    lease = [
        Row('lease held in page faults', '% of wall', [s_rate('fault.cyc', 'ps5: lease: held n/cyc', ['fault.cyc'], cyc_pct)]),
        Row('lease held, all classes', '% of wall',
            [s_rate('sys+fault+ext', 'ps5: lease: held n/cyc', ['sys.cyc', 'fault.cyc', 'ext.cyc'], cyc_pct)]),
        Row('lease holds', '/s', [s_rate('holds', 'ps5: lease: held n/cyc', ['sys.n', 'fault.n', 'ext.n'])]),
        Row('lease waits', '/s', [s_rate('waits', 'ps5: lease: wait-kind', ['any.n'])]),
        Row('lease wait time', '% of wall', [s_rate('wait', 'ps5: lease: wait-kind', ['any.cyc'], cyc_pct)]),
        Row('page fault calls', '/s', [s_rate('fault calls', 'ps5: lease: fault', ['calls'])]),
    ]
    proj = [
        Row('projection ops', '/s',
            [s_rate('map', 'ps5: lease: ops n/cyc/max', ['map.n']), s_rate('unmap', 'ps5: lease: ops n/cyc/max', ['unmap.n']),
             s_rate('prot', 'ps5: lease: ops n/cyc/max', ['prot.n'])]),
        Row('projection op time', '% of wall',
            [s_rate('map', 'ps5: lease: ops n/cyc/max', ['map.cyc'], cyc_pct),
             s_rate('unmap', 'ps5: lease: ops n/cyc/max', ['unmap.cyc'], cyc_pct),
             s_rate('prot', 'ps5: lease: ops n/cyc/max', ['prot.cyc'], cyc_pct)]),
    ]
    gpu = [
        Row('gpu ctrlq outstanding', 'requests', [s_gauge('outstanding', 'ps5: gpu ctrlq', ['outstanding'])]),
        Row('gpu job wait (mean per window)', 'ms', [w_trace('GPU_JOB_WAIT', 'core', mean_ms('core', 'GPU_JOB_WAIT'))]),
        Row('gpipe queue wait (max over cmd types)', 'us', [s_gauge('q_avg', 'ps5: gpipe cmd', ['q_avg.avg'], how='max')]),
        Row('gpipe fence latency (max over contexts)', 'us', [s_gauge('fence_avg', 'ps5: gpipe ctx', ['fence_avg.avg'], how='max')]),
    ]
    ring = [
        Row('venus ring: max batch (per window)', 'KiB',
            [w_trace('batch max', 'gpud', lambda w: (agg.ring.get(w['win']) or [0])[0] / 1024.0)], fixed_max=128),
        Row('venus ring: batch busy', '% of window',
            [w_trace('batch busy', 'gpud', span_frac('gpud', 'VIRGL_RING_BATCH'))], fixed_max=100),
        Row('ring-worker thread CPU', '% of window',
            [w_trace('ring-worker', 'gpud',
                     lambda w: (agg.cpu.get(w['win'], {}).get(('n', 'gpud', 'ring-worker'), 0)) / (w['t1'] - w['t0']) * 100.0)],
            fixed_max=100),
        Row('venus lane drains', '/s', [w_trace('lane drains', 'gpud', cnt('gpud', 'VIRGL_LANE_DRAIN'), True)]),
        Row('venus ring max_bytes / cap (text)', 'ratio',
            [Trace('max_bytes/cap', lambda c: ratio_pieces(c.S, 'gpud venus ring', 'max_bytes', 'cap'), 'series', 'venus',
                   S.find_all('gpud venus ring', ['max_bytes', 'cap']))], fixed_max=1.0),
        Row('venus ring near_full (text)', 'per 15 s',
            [s_gauge('near_full', 'gpud venus ring', ['near_full'], layer='venus')]),
    ]
    blk = [
        Row('blk requests queued', '/s', [w_trace('MEM_BLK_QUEUE', 'core', cnt('core', 'MEM_BLK_QUEUE'), True)]),
        Row('blk backend latency (mean per window)', 'ms', [w_trace('MEM_BLK_BACKEND', 'core', mean_ms('core', 'MEM_BLK_BACKEND'))]),
        Row('blk host-read waits (span / window)', 'threads',
            [w_trace('MEM_BLK_HOST_READ', 'core', span_frac('core', 'MEM_BLK_HOST_READ', False))]),
        Row('blkdiag queued (sum q.*)', 'requests',
            [s_gauge('q.*', 'ps5: blkdiag', ['q.wt', 'q.wb', 'q.fl', 'q.rd'])]),
        Row('mw host.wait_ms wait', 'ms/s', [s_rate('wait_ms', 'ps5: mw', ['wait_ms'], key='host.wait_ms')]),
        Row('mw blk.worker waits', '/s', [s_rate('w', 'ps5: mw', ['w'], key='blk.worker')]),
    ]
    net = [
        Row('network ops (NET_EXEC)', '/s', [w_trace('NET_EXEC', 'core', cnt('core', 'NET_EXEC'), True)]),
        Row('network worker queue (mean per window)', 'ms', [w_trace('NET_QUEUE', 'core', mean_ms('core', 'NET_QUEUE'))]),
        Row('host sockets live', 'sockets', [s_gauge('live', 'ps5: stats: host-sockets', ['live'])]),
        Row('mw net.worker waits', '/s', [s_rate('w', 'ps5: mw', ['w'], key='net.worker')]),
    ]
    psi = lambda res, kind: S.find('guest-sample', kind + '.avg10', '/proc/pressure/' + res)  # noqa: E731

    def psi_trace(name, res, kind):
        sids = psi(res, kind)
        return Trace(name, lambda c, sids=sids: gauge_pieces(c.S, sids) if sids else [], 'series', None, sids)

    mem = [
        Row('PSI some avg10', '%', [psi_trace('cpu', 'cpu', 'some'), psi_trace('memory', 'memory', 'some'),
                                    psi_trace('io', 'io', 'some')]),
        Row('PSI full avg10', '%', [psi_trace('cpu', 'cpu', 'full'), psi_trace('memory', 'memory', 'full'),
                                    psi_trace('io', 'io', 'full')]),
        Row('guest MemAvailable', 'GiB', [s_gauge('MemAvailable', 'guest-sample', ['MemAvailable'], 1.0 / (1 << 20))]),
        Row('guest major faults', '/s', [s_rate('pgmajfault', 'guest-sample', ['pgmajfault'], key='/proc/vmstat')]),
        Row('MEM_FAULT records', '/s', [w_trace('MEM_FAULT', 'core', cnt('core', 'MEM_FAULT'), True)]),
        Row('host compositor RSS', 'GiB', [s_gauge('current_kb', 'host-memory: own-rss', ['current_kb'], 1.0 / (1 << 20))]),
    ]
    heap = host_heap_rows(agg, S, s_gauge)
    jbd2 = [Row('jbd2 transactions', '/s',
                [s_rate('transactions', 'guest-sample', ['transactions'], key=lambda k: k.startswith('/proc/fs/jbd2/'))])]
    sysprof = sysprof_rows(S, s_gauge)
    return [('lease', lease)] + ([('syscall transport (sysprof)', sysprof)] if sysprof else []) + \
           [('projection ops', proj), ('gpu queue / fence latency', gpu),
            ('gpud venus ring and lanes', ring), ('blk', blk), ('network', net), ('memory / PSI', mem)] + \
           ([('host heap', heap)] if heap else []) + [('jbd2', jbd2)]


# ------------------------------------------------------------------------------------------------------------------
# geometry and shared drawing

class Ctx:
    def __init__(self, agg, S, t0, t1, caps):
        self.agg, self.S, self.t0, self.t1, self.caps = agg, S, t0, t1, caps
        self.span = t1 - t0

    def x(self, t):
        return LEFT + (t - self.t0) / self.span * PW


def split_runs(pieces, hole, t0, t1, coarse=None):
    """(runs, holes, coarse_pieces): runs of valued, contiguous pieces; hatched holes; dashed long pieces."""
    runs, holes, longs = [], [], []
    cur = []
    prev_end = None
    first = True
    for p in pieces:
        if first:
            first = False
            if hole is not None and p[0] - t0 > hole:
                holes.append((t0, p[0]))
        elif hole is not None and p[0] - prev_end > hole:
            holes.append((prev_end, p[0]))
            if cur:
                runs.append(cur)
                cur = []
        prev_end = max(prev_end, p[1]) if prev_end is not None else p[1]
        if p[2] is None:
            if cur:
                runs.append(cur)
                cur = []
        elif coarse is not None and p[1] - p[0] > coarse:
            if cur:
                runs.append(cur)
                cur = []
            longs.append(p)
        else:
            cur.append(p)
    if cur:
        runs.append(cur)
    if first:
        if hole is not None:
            holes.append((t0, t1))
    elif hole is not None and t1 - prev_end > hole:
        holes.append((prev_end, t1))
    return runs, holes, longs


def _vertices(run, ctx, ymap):
    pts = []
    for ta, tb, v in run:
        y = ymap(v)
        pts.append((ctx.x(ta), y))
        if tb > ta:
            pts.append((ctx.x(tb), y))
    if len(pts) > 3 * PW:
        cols = {}
        for x, y in pts:
            c = int(x)
            e = cols.get(c)
            if e is None:
                cols[c] = [y, y, y]
            else:
                e[0] = min(e[0], y)
                e[1] = max(e[1], y)
                e[2] = y
        pts = []
        for c in sorted(cols):
            lo, hi, last = cols[c]
            pts.append((c, lo))
            pts.append((c + 0.5, hi))
    return pts


def hole_ns(trace, ctx, series_rule=None):
    h = trace.hole
    if h == 'none':
        return None
    if h == 'window':
        return int(1.6 * ctx.agg.cadence_ns - 0.125 * NS)
    if h == 'series':
        return series_rule
    return h


def series_hole(ctx, trace):
    best = None
    for sid in trace.needs:
        r = ctx.S.rule(sid)
        if r:
            ns = int(r[0] * r[1])
            best = ns if best is None else max(best, ns)
    return best


def section(svg, ctx, y, title):
    """Section title on the left, guest-second tick labels across; returns the y where content starts."""
    svg.text(8, y + 12, title, 12, '#000', weight='bold')
    draw_axis_labels(svg, ctx, y + 12)
    return y + 20


def draw_axis_labels(svg, ctx, y, top=True):
    step = nice_step(ctx.span / NS, 12)
    t = math.ceil(ctx.t0 / NS / step) * step
    while t * NS <= ctx.t1:
        x = ctx.x(t * NS)
        svg.text(x, y, f'{t:g}', 9, '#666', 'middle')
        t += step


def draw_grid(svg, ctx, y0, y1):
    step = nice_step(ctx.span / NS, 12)
    t = math.ceil(ctx.t0 / NS / step) * step
    out = []
    while t * NS <= ctx.t1:
        x = ctx.x(t * NS)
        out.append(f'<line x1="{x:.1f}" y1="{y0}" x2="{x:.1f}" y2="{y1}" stroke="#e6e6e6" stroke-width="1"/>')
        t += step
    svg.insert_first(''.join(out))


def draw_row(svg, ctx, y, h, row, built, notrec):
    """One small multiple: plot box, hatched holes per trace, lines, left label with legend."""
    svg.rect(LEFT, y, PW, h, '#fbfbfb', stroke='#d0d0d0', stroke_width=1)
    ymax = row.fixed_max or 0.0
    series = []
    allvals = []
    for tr, pieces in built:
        pieces = clip_pieces(pieces, ctx.t0, ctx.t1)
        hole = hole_ns(tr, ctx, series_hole(ctx, tr))
        runs, holes, longs = split_runs(pieces, hole, ctx.t0, ctx.t1, coarse=hole)
        vals = [p[2] for p in pieces if p[2] is not None]
        allvals += vals
        series.append((tr, pieces, runs, holes, longs, vals))
    clipped_max = None
    if allvals:
        mx = max(allvals)
        if row.fixed_max:
            ymax = max(ymax, min(mx, row.fixed_max * 1.2))
        else:
            allvals.sort()
            p995 = allvals[min(len(allvals) - 1, int(len(allvals) * 0.995))]
            if p995 > 0 and mx > 8 * p995:
                ymax, clipped_max = p995 * 1.2, mx
            else:
                ymax = mx
    if ymax <= 0:
        ymax = 1.0
    top = y + 3
    hh = h - 6

    def ymap(v):
        return top + hh - min(v, ymax * 1.2) / ymax * hh

    svg.text(8, y + 12, row.label, 10.5, '#222')
    ly = y + 24
    for i, (tr, pieces, runs, holes, longs, vals) in enumerate(series):
        color = PALETTE[i % len(PALETTE)]
        reason = notrec.get(tr.layer) if tr.layer else None
        if reason:
            holes, runs, longs = [(ctx.t0, ctx.t1)], [], []
        elif not pieces:
            holes = [(ctx.t0, ctx.t1)]
        hatch = svg.hatch(color if len(series) > 1 else '#999', '#fbfbfb', 5, 0.55)
        for a, b in holes:
            if b > a:
                svg.rect(ctx.x(a), top, max(ctx.x(b) - ctx.x(a), 1), hh, hatch)
        for run in runs:
            svg.polyline(_vertices(run, ctx, ymap), color, stroke_width=1.1, stroke_linejoin='round')
        for ta, tb, v in longs:
            y_ = ymap(v)
            svg.line(ctx.x(ta), y_, ctx.x(tb), y_, color, stroke_width=1.1, stroke_dasharray='4 3')
        if reason:
            tag = f'{tr.name}: not recorded ({reason})'
        elif not pieces:
            tag = f'{tr.name}: no data in this session'
        else:
            tag = tr.name if len(series) > 1 else ''
        if len(series) > 1 or tag:
            svg.rect(8, ly - 8, 8, 8, color)
            svg.text(20, ly, tag, 9, '#444')
            ly += 11
    svg.text(WIDTH - RIGHT + 6, y + 10, f'{ymax:.3g}' + ('*' if clipped_max else ''), 9, '#555')
    if clipped_max:
        svg.text(WIDTH - RIGHT + 6, y + 36, f'max {clipped_max:.3g}', 7.5, '#b71c1c')
    svg.text(WIDTH - RIGHT + 6, y + h - 2, '0', 9, '#999')
    svg.text(WIDTH - RIGHT + 6, y + h / 2 + 3, row.unit, 8, '#888')
    if len(series) == 1 and not (reason := (notrec.get(series[0][0].layer) if series[0][0].layer else None)) \
            and series[0][1]:
        svg.text(8, y + 25, f'{series[0][0].name} · {row.unit}', 9, '#777')
    return series


# ------------------------------------------------------------------------------------------------------------------
# frames panel

def frame_traces(ctx):
    S, agg = ctx.S, ctx.agg
    flips = S.find('VideoOut flip complete', 'count') + S.find('VideoOut pressure', 'count')
    sc_f = S.find('ps5: gpu sc window', 'frames')
    gp_f = S.find('ps5: gpipe win', 'frames')
    gp_ms = S.find('ps5: gpipe win', 'ms')
    k = agg.kind_ids.get((0, 'DRM_ATOMIC'))
    out = []
    out.append(Trace('guest scanout (gpu sc window frames)',
                     lambda c: interval_pieces(c.S, sc_f, gp_ms) if sc_f else [], hole=int(1.7 * 16 * NS),
                     needs=sc_f + gp_ms))

    def flip_build(c):
        items = []
        for sid in flips:
            items += list(zip(*c.S.points(sid)))
        items.sort()
        pieces, prev = [], None
        for t, v in items:
            if prev is not None and t > prev[0] and v >= prev[1]:
                if t - prev[0] > 0:
                    pieces.append((prev[0], t, (v - prev[1]) * NS / (t - prev[0])))
            prev = (t, v)            # a counter reset re-bases here instead of skipping until it climbs back
        return pieces
    out.append(Trace('VideoOut flips (count deltas)', flip_build, hole='none', needs=flips))
    out.append(Trace('kwin DRM_ATOMIC (per sampled window)',
                     lambda c: window_pieces(c.agg, 'core', lambda w: agg.cnt.get((w['win'], 0, k), 0), True)
                     if k is not None else [], hole='window', layer='core'))
    out.append(Trace('gpipe frames',
                     lambda c: interval_pieces(c.S, gp_f, gp_ms) if gp_f else [], hole=int(1.7 * 16 * NS),
                     needs=gp_f + gp_ms))
    return out


def draw_frames(svg, ctx, y, notrec, caps_note):
    traces = frame_traces(ctx)
    ctx.S.load([sid for t in traces for sid in t.needs])
    h = 150
    y = section(svg, ctx, y, 'frames per second (guest time, s)')
    svg.rect(LEFT, y, PW, h, '#fbfbfb', stroke='#c0c0c0')
    built = [(t, t.build(ctx)) for t in traces]
    ymax = 0.0
    clipped = []
    for tr, pieces in built:
        pieces = clip_pieces(pieces, ctx.t0, ctx.t1)
        clipped.append((tr, pieces))
        vals = [p[2] for p in pieces if p[2] is not None]
        if vals:
            ymax = max(ymax, max(vals))
    ymax = ymax * 1.06 or 1.0
    top = y + 4
    hh = h - 8

    def ymap(v):
        return top + hh - v / ymax * hh

    step = nice_step(ymax, 5)
    g = 0.0
    while g <= ymax:
        yy = ymap(g)
        svg.line(LEFT, yy, LEFT + PW, yy, '#e4e4e4', stroke_width=0.6)
        svg.text(LEFT - 4, yy + 3, f'{g:g}', 9, '#777', 'end')
        g += step
    # frame-gap bands (zero DRM_ATOMIC across consecutive sampled windows)
    runs = ctx.agg.frame_gap_runs(ctx.agg.windows_in(ctx.t0, ctx.t1))
    for a, b, n, nc, oa, ob in runs:
        a, b, oa, ob = max(a, ctx.t0), min(b, ctx.t1), max(oa, ctx.t0), min(ob, ctx.t1)
        svg.rect(ctx.x(oa), y, max(ctx.x(ob) - ctx.x(oa), 1.5), h, '#e53935', fill_opacity=0.08)
        svg.rect(ctx.x(a), y, max(ctx.x(b) - ctx.x(a), 1.5), h, '#e53935', fill_opacity=0.15)
        svg.line(ctx.x(a), y, ctx.x(a), y + h, '#e53935', stroke_width=0.8)
        svg.line(ctx.x(b), y, ctx.x(b), y + h, '#e53935', stroke_width=0.8)
        if ctx.x(b) - ctx.x(a) > 34:
            svg.text((ctx.x(a) + ctx.x(b)) / 2, y + 11, f'frame gap {a / NS:.0f}–{b / NS:.0f} s', 9, '#b71c1c', 'middle')
    lanes_y = y + h + 6
    ctx.frame_runs = runs
    ctx.frame_stats = []
    hatch = svg.hatch('#555', '#ffffff', 4, 0.9)
    notes = []
    for i, (tr, pieces) in enumerate(clipped):
        color = PALETTE[i % len(PALETTE)]
        reason = notrec.get(tr.layer) if tr.layer else None
        hole = hole_ns(tr, ctx, None)
        rr, holes, longs = split_runs(pieces, hole, ctx.t0, ctx.t1, coarse=hole)
        if reason or not pieces:
            rr, holes, longs = [], [(ctx.t0, ctx.t1)], []
        for run in rr:
            svg.polyline(_vertices(run, ctx, ymap), color, stroke_width=(2.8, 1.3, 1.3, 0.9)[i % 4], stroke_linejoin='round')
        for ta, tb, v in longs:
            svg.line(ctx.x(ta), ymap(v), ctx.x(tb), ymap(v), color, stroke_width=1.3, stroke_dasharray='4 3')
        ly = lanes_y + i * 11
        svg.rect(LEFT, ly, PW, 8, color, fill_opacity=0.35)
        for a, b in holes:
            if b > a:
                svg.rect(ctx.x(a), ly, max(ctx.x(b) - ctx.x(a), 1), 8, hatch)
        vals = [p[2] for p in pieces if p[2] is not None]
        covered = sum(max(0, min(p[1], ctx.t1) - max(p[0], ctx.t0)) for p in pieces if p[2] is not None)
        svg.rect(8, ly, 8, 8, color)
        svg.text(LEFT - 6, ly + 8, tr.name, 9, '#333', 'end')
        if reason:
            notes.append(f'{tr.name}: not recorded ({reason})')
        elif not pieces:
            notes.append(f'{tr.name}: no data in this session')
        else:
            notes.append(f'{tr.name}: {len(vals)} intervals, {covered / ctx.span * 100:.0f}% of the axis has data')
        ctx.frame_stats.append((tr.name, len(vals), covered / ctx.span, bool(holes)))
    ny = lanes_y + 11 * len(clipped) + 9
    svg.text(LEFT, ny, 'lanes: tinted = data, hatched = no data · ' + ' · '.join(notes), 8.5, '#666')
    if runs:
        svg.text(LEFT, ny + 11, f'red bands: {len(runs)} run(s) of zero kwin DRM_ATOMIC over ≥ 2 consecutive sampled '
                 f'windows (resolution = one ~{ctx.agg.cadence_ns / NS:.3g} s sampling period); dashed = long interval '
                 f'average', 8.5, '#b71c1c')
    svg.text(WIDTH - RIGHT + 6, y + 10, 'fps', 9, '#555')
    return ny + 20


# ------------------------------------------------------------------------------------------------------------------
# heat strip

def heat_rows(ctx, n_rows):
    agg = ctx.agg
    wins = agg.windows_in(ctx.t0, ctx.t1)
    tot = agg.proc_cpu(wins)
    order = sorted(tot.items(), key=lambda kv: -kv[1])
    return wins, tot, order[:n_rows], order[n_rows:]


def heat_matrix(agg, wins, rows, rest_keys, nb, binw, t0):
    """(sums, denom): per-row, per-bin CPU ms sums and the number of windows where that row's own layer
    was usable. denom == 0 means no data (drawn hatched), never zero CPU. The 'other' row (pk None)
    counts windows where any of its layers was usable."""
    sums = [[0.0] * nb for _ in rows]
    denom = [[0] * nb for _ in rows]
    ridx = {pk: i for i, pk in enumerate(rows) if pk is not None}
    for w in wins:
        b = min(nb - 1, int(((w['t0'] + w['t1']) // 2 - t0) / binw))
        wid = w['win']
        for i, pk in enumerate(rows):
            if pk is not None:
                layer = 'core' if pk[0] == 'g' else pk[1]
                if agg.usable(wid, layer):
                    denom[i][b] += 1
        if rows and rows[-1] is None and any(agg.usable(wid, l) for l in ('core', 'gpud', 'comp')):
            denom[-1][b] += 1
        for pk, v in (agg.cpu.get(wid) or {}).items():
            layer = 'core' if pk[0] == 'g' else pk[1]
            if not agg.usable(wid, layer):
                continue
            i = ridx.get(pk)
            if i is None and pk in rest_keys:
                i = len(rows) - 1
            if i is not None:
                sums[i][b] += v / 1e6
    return sums, denom


def drop_share(dropped, declared):
    """dropped / (declared + dropped): `declared` counts only the records that were kept."""
    tot = declared + dropped
    return dropped / tot if tot > 0 else None


def extend_to_events(agg, t0, t1):
    """Whole-session axis: widen [t0, t1) so launch, session-end and pre-window events are inside."""
    ts = [e[0] for e in agg.events]
    if not ts:
        return t0, t1
    return min(t0, min(ts)), max(t1, max(ts) + 1)


def draw_heat(svg, ctx, y, n_rows):
    agg = ctx.agg
    wins, tot, top, rest = heat_rows(ctx, n_rows)
    y = section(svg, ctx, y, f'CPU per process (THR_CPU), top {min(n_rows, len(tot))} of {len(tot)} processes')
    cell_h = 15
    if not top:
        svg.rect(LEFT, y, PW, 20, svg.hatch('#999', '#fbfbfb'), stroke='#c0c0c0')
        svg.text(LEFT + 8, y + 14, 'no THR_CPU records in this interval (not recorded)', 10, '#555')
        return y + 30
    rows = [pk for pk, _ in top]
    labels = [agg.proc_label(pk) for pk in rows]
    rest_keys = {pk for pk, _ in rest}
    if rest:
        rows.append(None)
        labels.append(f'other ({len(rest)} processes)')
    nb = min(2400, max(1, int(math.ceil(ctx.span / agg.cadence_ns))))
    binw = ctx.span / nb
    sums, denom = heat_matrix(agg, wins, rows, rest_keys, nb, binw, ctx.t0)
    vals = []
    for i, r in enumerate(sums):
        for b in range(nb):
            if denom[i][b]:
                r[b] /= denom[i][b]
                if r[b] > 0:
                    vals.append(r[b])
    vals.sort()
    vmax = vals[min(len(vals) - 1, int(len(vals) * 0.995))] if vals else 1.0
    vmax = max(vmax, 1e-9)
    pix = bytearray(nb * len(rows) * 4)
    for i, r in enumerate(sums):
        for b in range(nb):
            if denom[i][b]:
                rr, gg, bb = colormap(r[b] / vmax)
                o = (i * nb + b) * 4
                pix[o:o + 4] = bytes((rr, gg, bb, 255))
    png = png_rgba(nb, len(rows), pix)
    h = cell_h * len(rows)
    svg.rect(LEFT, y, PW, h, svg.hatch('#888', '#ffffff', 5, 0.7), stroke='#c0c0c0')
    svg.image_png(LEFT, y, PW, h, png)
    for i, lab in enumerate(labels):
        pk = rows[i]
        total = tot[pk] if pk is not None else sum(v for k, v in rest)
        svg.text(LEFT - 6, y + i * cell_h + 11, lab[:44], 9.5, '#222', 'end')
        svg.text(WIDTH - RIGHT + 6, y + i * cell_h + 11, f'{total / 1e9:.2f} s', 9, '#555')
    yb = y + h + 8
    n = 48
    svg.text(LEFT, yb + 9, 'CPU ms per 125 ms window:', 9, '#555')
    for i in range(n):
        r, g, b = colormap(i / (n - 1))
        svg.rect(LEFT + 150 + i * 4, yb, 4, 9, f'rgb({r},{g},{b})')
    svg.text(LEFT + 150 + n * 4 + 4, yb + 9, f'0 … {vmax:.0f} ms (clipped at p99.5; several threads can exceed 125 ms in '
             f'one window); hatched = no sampled window; columns = windows (binned if more than {nb})', 9, '#555')
    return yb + 22


# ------------------------------------------------------------------------------------------------------------------
# small multiples, events, coverage

def not_recorded(ctx):
    """{capability name: reason} for layers the capability matrix or the window table says were not captured."""
    caps = ctx.caps or {}
    out = {}
    present = {l for w in ctx.agg.windows for l in w['layers']}
    for layer in ('core', 'gpud', 'comp'):
        state = caps.get(layer)
        if layer not in present:
            out[layer] = f'layer {layer}: no windows' + (f', capability {state}' if state else '')
        elif state and state != 'on':
            out[layer] = f'layer {layer}: {state}'
    if caps.get('venus') not in (None, 'on'):
        out['venus'] = f'venus: {caps.get("venus")}'
    return out


def sat_runs(ctx, threshold=0.9):
    """Windows where the venus ring batch span fills >= threshold of the window: [(t0, t1, n)] runs and totals."""
    agg = ctx.agg
    k = agg.kind_ids.get((1, 'VIRGL_RING_BATCH'))
    if k is None:
        return [], 0, 0
    runs, cur, n_sat, n_all = [], None, 0, 0
    for w in agg.windows_in(ctx.t0, ctx.t1):
        if 'gpud' not in w['layers'] or not agg.usable(w['win'], 'gpud'):
            continue
        n_all += 1
        busy = agg.dsum.get((w['win'], 1, k), 0) / (w['t1'] - w['t0'])
        if busy >= threshold:
            n_sat += 1
            if cur and w['t0'] - cur[1] <= 1.6 * agg.cadence_ns:
                cur[1], cur[2] = w['t1'], cur[2] + 1
            else:
                cur = [w['t0'], w['t1'], 1]
                runs.append(cur)
    return runs, n_sat, n_all


def draw_groups(svg, ctx, y, notrec, groups):
    sat, n_sat, n_all = sat_runs(ctx)
    ctx.sat = (sat, n_sat, n_all)
    y = section(svg, ctx, y, 'subsystems')
    for title, rows in groups:
        svg.rect(0, y - 3, WIDTH, 15, '#eef1f5')
        head = title
        if title.startswith('gpud venus ring'):
            head += (f'   —   saturated (ring batch busy ≥ 90% of window): {n_sat} of {n_all} usable windows'
                     if n_all else '   —   no usable gpud windows')
        svg.text(8, y + 8, head, 10.5, '#222', weight='bold')
        y += 17
        g0 = y
        for row in rows:
            built = [(t, t.build(ctx) if not (t.layer and notrec.get(t.layer)) else []) for t in row.traces]
            draw_row(svg, ctx, y, ROW_H if len(row.traces) == 1 else ROW_H + 8 * (len(row.traces) - 1), row, built, notrec)
            y += (ROW_H if len(row.traces) == 1 else ROW_H + 8 * (len(row.traces) - 1)) + ROW_GAP
        if title.startswith('gpud venus ring'):
            for a, b, n in sat:
                svg.rect(ctx.x(a), g0, max(ctx.x(b) - ctx.x(a), 1.5), y - g0 - ROW_GAP, '#e53935', fill_opacity=0.10)
    return y


def draw_events(svg, ctx, y):
    evs = [e for e in ctx.agg.events if ctx.t0 <= e[0] < ctx.t1]
    by = defaultdict(list)
    for e in evs:
        by[e[2]].append(e[0])
    classes = [c for c in CLASS_ORDER if c in by] + sorted(c for c in by if c not in CLASS_ORDER)
    y = section(svg, ctx, y, 'events by class')
    if not classes:
        svg.text(LEFT, y + 10, 'no events in this interval', 10, '#777')
        return y + 20
    for c in classes:
        color = CLASS_COLORS.get(c, '#555')
        svg.rect(LEFT, y, PW, 12, '#fbfbfb', stroke='#e0e0e0', stroke_width=0.6)
        ticks = by[c]
        op = 0.35 if c in NOISE_CLASSES else 0.9
        parts = []
        last = None
        for t in sorted(ticks):
            x = round(ctx.x(t), 1)
            if x == last:
                continue
            last = x
            parts.append(f'M{x},{y + 1}v10')
        svg.add(f'<path d="{"".join(parts)}" stroke="{color}" stroke-width="1.2" stroke-opacity="{op}" fill="none"/>')
        svg.text(LEFT - 6, y + 10, f'{c}', 9.5, color, 'end')
        svg.text(WIDTH - RIGHT + 6, y + 10, f'{len(ticks)}', 9, '#555')
        y += 15
    return y + 6


def draw_coverage(svg, ctx, y, notrec):
    agg = ctx.agg
    y = section(svg, ctx, y, 'coverage')
    hatch = svg.hatch('#888', '#ffffff', 5, 0.7)
    cad = agg.cadence_ns
    for layer in ('core', 'gpud', 'comp'):
        svg.rect(LEFT, y, PW, 12, '#fbfbfb', stroke='#d0d0d0', stroke_width=0.6)
        reason = notrec.get(layer)
        cells = [(w, w['layers'][layer]['state']) for w in agg.windows_in(ctx.t0, ctx.t1) if layer in w['layers']]
        if reason or not cells:
            svg.rect(LEFT, y, PW, 12, hatch)
            svg.text(LEFT + 6, y + 10, 'not recorded' + (f' ({reason})' if reason else ''), 9, '#444')
        else:
            svg.rect(LEFT, y, PW, 12, hatch)
            cols = {}
            prio = {'partial-unexplained': 3, 'partial-lap': 2, 'partial-live': 1, 'complete': 0}
            for w, st in cells:
                mid = (w['t0'] + w['t1']) // 2
                x0 = max(LEFT, ctx.x(mid - cad // 2))
                x1 = min(LEFT + PW, ctx.x(mid + cad // 2))
                for c in range(int(x0), int(max(x0, x1 - 1e-9)) + 1):
                    if prio[st] >= prio.get(cols.get(c, 'complete'), 0) or c not in cols:
                        cols[c] = st
            run_st, run_x = None, None
            xs = sorted(cols)
            out = []
            for c in xs + [None]:
                if run_st is not None and (c is None or cols[c] != run_st or c != last_c + 1):
                    out.append((run_x, last_c + 1, run_st))
                    run_st = None
                if c is not None and run_st is None:
                    run_st, run_x = cols[c], c
                if c is not None:
                    last_c = c
            for a, b, st in out:
                svg.rect(a, y, b - a, 12, STATE_COLORS[st])
        n_states = defaultdict(int)
        for w in agg.windows_in(ctx.t0, ctx.t1):
            if layer in w['layers']:
                n_states[w['layers'][layer]['state']] += 1
        svg.text(LEFT - 6, y + 10, f'{layer} windows', 9.5, '#222', 'end')
        svg.text(WIDTH - RIGHT + 6, y + 10, ' '.join(f'{k[:8]}:{v}' for k, v in sorted(n_states.items())), 8, '#555')
        y += 16
    # lap notices
    svg.rect(LEFT, y, PW, 12, '#fbfbfb', stroke='#d0d0d0', stroke_width=0.6)
    laps = [e for e in agg.events if e[2] == 'lap' and ctx.t0 <= e[0] < ctx.t1]
    parts = []
    last = None
    for e in sorted(laps):
        x = round(ctx.x(e[0]), 1)
        if x != last:
            parts.append(f'M{x},{y + 1}v10')
            last = x
    if parts:
        svg.add(f'<path d="{"".join(parts)}" stroke="{STATE_COLORS["partial-lap"]}" stroke-width="1.2" fill="none"/>')
    svg.text(LEFT - 6, y + 10, 'lap notices', 9.5, '#222', 'end')
    svg.text(WIDTH - RIGHT + 6, y + 10, str(len(laps)), 9, '#555')
    y += 16
    # drop share
    shares = []
    for w in agg.windows_in(ctx.t0, ctx.t1):
        dec = sum(r['declared'] for r in w['layers'].values() if isinstance(r['declared'], int) and r['declared'] > 0)
        drp = sum(r['dropped'] for r in w['layers'].values() if isinstance(r['declared'], int) and r['declared'] > 0)
        shares.append((w['t0'], w['t1'], drop_share(drp, dec)))
    h = 30
    svg.rect(LEFT, y, PW, h, '#fbfbfb', stroke='#d0d0d0', stroke_width=0.6)
    vals = [s[2] for s in shares if s[2] is not None]
    mx = max(vals) if vals and max(vals) > 0 else 0.0
    ymax = max(mx, 0.01)

    def ymap(v):
        return y + h - 2 - v / ymax * (h - 4)
    runs, holes, longs = split_runs(shares, int(1.6 * cad - 0.125 * NS), ctx.t0, ctx.t1)
    for a, b in holes:
        svg.rect(ctx.x(a), y, max(ctx.x(b) - ctx.x(a), 1), h, hatch)
    for r in runs:
        svg.polyline(_vertices(r, ctx, ymap), '#c8312b', stroke_width=1)
    svg.text(LEFT - 6, y + 12, 'drop share', 9.5, '#222', 'end')
    svg.text(LEFT - 6, y + 23, 'dropped/declared', 8, '#777', 'end')
    svg.text(WIDTH - RIGHT + 6, y + 10, f'{ymax * 100:.2g}%', 9, '#555')
    y += h + 8
    xs = LEFT
    for st in ('complete', 'partial-live', 'partial-lap', 'partial-unexplained'):
        svg.rect(xs, y, 10, 10, STATE_COLORS[st])
        svg.text(xs + 14, y + 9, st, 9, '#444')
        xs += 130
    svg.rect(xs, y, 10, 10, hatch)
    svg.text(xs + 14, y + 9, f'no window (cell = one ~{cad / NS:.3g} s sampling period of one 125 ms window)', 9, '#444')
    return y + 22


# ------------------------------------------------------------------------------------------------------------------

def render(agg, S, t0, t1, n_rows):
    ctx = Ctx(agg, S, t0, t1, (agg.meta.get('capability') or {}).get('layers') or {})
    notrec = not_recorded(ctx)
    groups = catalogue(ctx)
    needs = []
    for _, rows in groups:
        for row in rows:
            for t in row.traces:
                needs += t.needs
    S.load(needs)
    svg = Svg(WIDTH, 0)
    y = 14
    meta = agg.meta
    bundle = meta.get('bundle') or {}
    svg.text(8, y + 6, f'pfview overview  {agg.run} / {agg.session_id}', 15, '#000', weight='bold')
    nwin = len(agg.windows_in(t0, t1))
    layers = {l: sum(1 for w in agg.windows_in(t0, t1) if l in w['layers']) for l in ('core', 'gpud', 'comp')}
    svg.text(8, y + 24, f'guest {t0 / NS:.1f} … {t1 / NS:.1f} s ({(t1 - t0) / NS:.0f} s)  ·  {nwin} sampled windows of 125 ms '
             f'every ~{agg.cadence_ns / NS:.3g} s (core {layers["core"]}, gpud {layers["gpud"]}, comp {layers["comp"]})  ·  '
             f'{agg.records:,} records  ·  end: {meta.get("end_class", "?")}', 10.5, '#333')
    caps = ctx.caps
    capline = ', '.join(f'{k}={v}' for k, v in sorted(caps.items())) or 'no capability matrix'
    svg.text(8, y + 38, f'capability: {capline}   ·   bundle kernel {bundle.get("kernel", "?")} frontend {bundle.get("frontend", "?")}'
             f'   ·   guest-time axis in seconds', 9.5, '#666')
    if notrec:
        svg.text(8, y + 51, 'not recorded: ' + '; '.join(sorted(notrec.values())), 9.5, '#b71c1c')
    y += 74
    y = draw_frames(svg, ctx, y, notrec, '') + 16
    y = draw_heat(svg, ctx, y, n_rows) + 8
    y = draw_groups(svg, ctx, y, notrec, groups) + 8
    y = draw_events(svg, ctx, y) + 8
    y = draw_coverage(svg, ctx, y, notrec) + 8
    svg.height = y
    draw_grid(svg, ctx, 70, y - 30)
    return svg, ctx


def run(spec, root, outdir):
    """Write overview.svg for the (single) session of `spec`; returns the basenames written."""
    sess = spec['sessions'][0]
    path = viewspec.store_dir(root, sess['run'], sess['session_id'])
    store = Store(path)
    t0, t1 = viewspec.resolve_interval(spec, path)
    agg = Agg(store).scan()
    if viewspec.is_whole_session(spec, path):
        t0, t1 = extend_to_events(agg, t0, t1)
    S = SeriesSet(store)
    n_rows = spec['options'].get('heat_rows') or spec['tracks']['expand_top_processes']
    svg, ctx = render(agg, S, t0, t1, max(1, n_rows))
    os.makedirs(outdir, exist_ok=True)
    svg.save(os.path.join(outdir, 'overview.svg'))
    return ['overview.svg']
