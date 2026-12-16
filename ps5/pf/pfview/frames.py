"""Display-line frame view: pf_analyze's per-frame layer breakdown, computed from a store.

The store holds clock-normalised records window by window. This module rebuilds
pf_analyze.Window objects from them (headers from windows.tsv, thread tables from
identity.tsv) and feeds them to pf_analyze's own WindowIndex / sampled_frames / GpuIndex /
per_frame, so the span building, LAYER_SPAN_PREFIXES and wall-clock unions are the analyzer's.

    result = compute(store_path, max_windows=120)      # frames + window quality
    write_svg(result, 'frames.svg')
    run(spec, root, outdir)                            # viewspec entry point used by the CLI

Differences from the text analyzer that follow from what the store keeps:
  * no 'path' lines: user PC samples cannot be resolved to DSO names, so `vkd3d` and `venus_enc`
    only have values for threads whose comm starts with vkd3d (otherwise `-` is not claimed:
    the analyzer reports them as unsplit);
  * `sampled_at` is not stored, so statistical expansion of event counts is not available
    (the layer table never uses it);
  * a TSC window grid is not stored: every layer whose window bounds agree with core's (within
    1 us, the analyzer's tolerance) is given core's grid so pf_analyze.geometry_mismatch
    behaves as on the raw log, and the core schema is treated as packed.
"""

import bisect
import json
import math
import os
from collections import Counter, defaultdict
from xml.sax.saxutils import escape

import pf_analyze as pa

from . import layers as L
from .store import REC_COLUMNS, Store

LAYERS = pa.LAYERS
NS_S = pa.NS_S
BOUNDARY_KINDS = ('DRM_RESOURCE_FLUSH', 'GPU_FRAME_MEMBER', 'DRM_ATOMIC', 'DRM_ATOMIC_PLANE',
                  'GPU_FRAME_STAGE')
DEFAULT_MAX_WINDOWS = 120
FRAME_COLUMNS = [name for name, _ in pa.LAYER_COLUMNS]
STATE_COLORS = {'complete': '#59a14f', 'partial-lap': '#edc948', 'partial-live': '#f28e2b',
                'partial-unexplained': '#e15759'}
SCAN_COLUMNS = ('win', 'layer', 'kind', 't', 'dur', 'tid', 'a', 'b', 'c')
TARGET_COLUMNS = ('tgt_cpu', 'vkd3d', 'venus_enc', 'tgt_offcpu')


# ------------------------------------------------------------------ store access

class Source:
    """One store plus the small tables every window build needs."""

    def __init__(self, path):
        self.path = path
        self.store = Store(path)
        self.meta = self.store.meta
        kinds = self.store.kinds()
        self.kind_names = [
            {int(n): v['name'] for n, v in kinds.get(layer, {}).items()} for layer in LAYERS]
        self.kind_numbers = [{name: n for n, name in names.items()} for names in self.kind_names]
        self.window_rows = defaultdict(dict)
        for row in self.store.windows():
            self.window_rows[row['win']][row['layer']] = row
        self._identity = None

    def name(self, layer_id, number):
        return self.kind_names[layer_id].get(number) or f'UNKNOWN_{number:#x}'

    def all_kind_names(self):
        return sorted({n for names in self.kind_names for n in names.values()})

    def identity_for(self, wids):
        """{wid: (threads, host_threads)} in pf_analyze's Window shape."""
        if self._identity is None:
            self._identity = self.store.identity()
        wids = sorted(wids)
        out = {w: ({}, {}) for w in wids}
        for row in self._identity:
            lo = bisect.bisect_left(wids, row['win_from'])
            hi = bisect.bisect_right(wids, row['win_to'])
            for w in wids[lo:hi]:
                threads, host = out[w]
                if row['gtid']:
                    threads[row['gtid']] = dict(btid=row['btid'], tgid=row['tgid'],
                                                comm=row['comm'])
                elif row['btid']:
                    host.setdefault(row['btid'], dict(pid=row['tgid'], name=row['comm']))
        return out

    def iter_window_rows(self, wids, columns=SCAN_COLUMNS):
        """Yield (wid, cols, lo, hi): row range [lo, hi) of window wid in the segment columns."""
        wids = sorted(wids)
        if not wids:
            return
        for seg in self.store.segments():
            mine = [w for w in wids if seg['win_lo'] <= w <= seg['win_hi']]
            if not mine:
                continue
            cols = {c: self.store.segment_column(seg, c) for c in columns}
            win = cols['win']
            for w in mine:
                lo = bisect.bisect_left(win, w)
                hi = bisect.bisect_right(win, w)
                yield w, cols, lo, hi


def candidate_windows(src, win_lo=None, win_hi=None, complete_only=False):
    """Window ids that have a core row with a header, in range, ascending.

    complete_only: also require the core row to be complete (compare must not mix windows that lost records).
    """
    out = []
    for w in sorted(src.window_rows):
        if (win_lo is not None and w < win_lo) or (win_hi is not None and w > win_hi):
            continue
        row = src.window_rows[w].get('core')
        if row is not None and row['declared'] >= 0 and row['t0_guest_ns'] >= 0 and (
                not complete_only or row['state'] == 'complete'):
            out.append(w)
    return out


def pick_windows(wids, max_windows):
    """Evenly spread subset of at most max_windows ids (all when max_windows is falsy)."""
    if not max_windows or len(wids) <= max_windows:
        return list(wids)
    return [wids[i * len(wids) // max_windows] for i in range(max_windows)]


def build_window(src, wid, cols, lo, hi, threads, host_threads, keep=None):
    """pf_analyze.Window of window `wid`; `keep` = per-layer kind-number sets (or None = all)."""
    layer, kind, t, dur, tid, a, b, c = (cols[n] for n in SCAN_COLUMNS[1:])
    names = src.kind_names
    records = []
    append = records.append
    Record = pa.Record
    for i in range(lo, hi):
        li = layer[i]
        k = kind[i]
        if keep is not None and k not in keep[li]:
            continue
        ti = t[i]
        append(Record(LAYERS[li], names[li].get(k) or f'UNKNOWN_{k:#x}', wid, ti, ti + dur[i],
                      tid[i], a[i], b[i], c[i]))
    win = pa.Window(wid)
    win.records = records
    win.threads = dict(threads)
    win.host_threads = dict(host_threads)
    rows = src.window_rows[wid]
    frontier = {}
    for i in range(hi - 1, lo - 1, -1):  # rows are time sorted: last row of a layer = its frontier
        li = layer[i]
        if LAYERS[li] not in frontier:
            frontier[LAYERS[li]] = t[i]
            if len(frontier) == len(LAYERS):
                break
    core = rows.get('core')
    for name in LAYERS:
        row = rows.get(name)
        if row is None or row['declared'] < 0:
            continue
        t0, t1 = row['t0_guest_ns'], row['t1_guest_ns']
        h = dict(t0=t0, t1=t1, base=t0, recs=row['declared'], dropped=row['dropped'], skipped=0,
                 sampled=row['sampled'], sampled_at=0, thinned=row['thinned'], stream=0,
                 stretched=row['stretched'], sampler_overruns=row['sampler_overruns'],
                 aligned_t0=t0, aligned_t1=t1)
        if core is not None and core['declared'] >= 0 and (
                name == 'core' or (abs(t0 - core['t0_guest_ns']) <= pa.WINDOW_GEOMETRY_TOLERANCE_NS
                                   and abs(t1 - core['t1_guest_ns']) <= pa.WINDOW_GEOMETRY_TOLERANCE_NS)):
            h['tsc0'], h['tsc1'] = core['t0_guest_ns'], core['t1_guest_ns']
        h['retained_t1'] = min(t1, max(t0, frontier.get(name, t0))) if h['dropped'] else t1
        win.layer_headers[name] = h
    return win


# ------------------------------------------------------------------ analysis

def kind_counts(src):
    """{'layer:KIND': records} over the whole session (column scan, no Record objects)."""
    counts = Counter()
    for seg in src.store.segments():
        layer = src.store.segment_column(seg, 'layer')
        kind = src.store.segment_column(seg, 'kind')
        for (li, k), n in Counter(zip(layer, kind)).items():
            counts[f'{LAYERS[li]}:{src.name(li, k)}'] += n
    return dict(counts)


def kinds_by_layer_names(counts):
    """Kind names with at least one record in the session."""
    return sorted({key.split(':', 1)[1] for key in counts})


def keep_sets(src, allowed):
    """Per-layer kind-number sets for a filter of 'layer:KIND' keys (None keeps every kind)."""
    if allowed is None:
        return None
    allowed = set(allowed)
    return [{n for n, name in names.items() if f'{LAYERS[li]}:{name}' in allowed}
            for li, names in enumerate(src.kind_names)]


def choose_family(src, wids, keep):
    """pf_analyze.choose_boundary over `wids`, building only the boundary kinds' records."""
    only = [set() for _ in LAYERS]
    for li, numbers in enumerate(src.kind_numbers):
        for name in BOUNDARY_KINDS:
            if name in numbers and (keep is None or numbers[name] in keep[li]):
                only[li].add(numbers[name])
    ident = src.identity_for(wids)
    counts = {source: 0 for source in pa.BOUNDARY_SOURCES}
    per_window = {}
    indexes = []
    for wid, cols, lo, hi in src.iter_window_rows(wids):
        win = build_window(src, wid, cols, lo, hi, {}, {}, keep=only)
        quality = win.quality()
        if 'core' not in quality or pa.geometry_mismatch(quality):
            continue
        index = pa.WindowIndex(win)
        indexes.append(index)
        per_window[wid] = {s: len(pa.sampled_frames(index, s)) for s in pa.BOUNDARY_SOURCES}
        for s, n in per_window[wid].items():
            counts[s] += n
    del ident
    source = next((s for s in pa.BOUNDARY_SOURCES if counts[s]), None)
    return source, counts, per_window


STATE_SEVERITY = ('complete', 'partial-lap', 'partial-live', 'partial-unexplained')


def worst_state(states):
    """The most severe window state (unknown states rank above every known one)."""
    worst, rank = 'complete', 0
    for st in states:
        r = STATE_SEVERITY.index(st) if st in STATE_SEVERITY else len(STATE_SEVERITY)
        if r > rank:
            worst, rank = st, r
    return worst


def window_info(src, wid):
    rows = src.window_rows[wid]
    return dict(win=wid, t0=min(r['t0_guest_ns'] for r in rows.values()),
                t1=max(r['t1_guest_ns'] for r in rows.values()),
                states={layer: row['state'] for layer, row in rows.items()},
                declared={layer: row['declared'] for layer, row in rows.items()},
                received={layer: row['received'] for layer, row in rows.items()},
                dropped={layer: row['dropped'] for layer, row in rows.items()})


def compact_frame(row):
    """The parts of a pf_analyze per_frame row the views use (JSON-able, small).

    The store keeps no VMA path names, so with PC samples the analyzer's share per DSO cannot
    match anything and would report a measured 0.0; the vkd3d / venus split is then not
    recorded here (None) rather than zero. Without PC samples the comm-based split stays.
    """
    layers = row['layers']
    target = layers['target']
    if target is not None and target['pc_samples']:
        target = dict(target, vkd3d_ms=None, venus_encode_ms=None, other_ms=None)
    return dict(window=row['window'], scanout=row['scanout'], t0=row['t0'], t1=row['t1'],
                scanout_ms=row['scanout_ms'], partial=row['partial'], coverage=row['coverage'],
                boundary_source=row['boundary_source'],
                layers=dict(target=target, wall_union_ms=layers['wall_union_ms']),
                stages_ms=row['stages_ms'], delivery=row['delivery'])


def compute(path, win_lo=None, win_hi=None, max_windows=DEFAULT_MAX_WINDOWS, kinds=None,
            progress=None, complete_only=False):
    """Per-frame layer breakdown of the store at `path`.

    kinds: optional iterable of kind names; every other kind is dropped before analysis (used by
    compare to look at the kinds both sides recorded). Returns a JSON-able dict.
    """
    src = Source(path)
    keep = keep_sets(src, kinds)
    all_wids = candidate_windows(src, win_lo, win_hi, complete_only)
    wids = pick_windows(all_wids, max_windows)
    log = progress or (lambda msg: None)
    log(f'{len(wids)} of {len(all_wids)} windows with a core header analysed')
    source, counts, per_window = choose_family(src, wids, keep)
    result = dict(run=src.meta['run'], session_id=src.meta['session_id'], path=path,
                  windows_total=len(src.window_rows), windows_candidate=len(all_wids),
                  windows_analysed=len(wids), max_windows=max_windows,
                  kind_filter=sorted(kinds) if kinds is not None else None,
                  boundary=dict(source=pa.BOUNDARY_SOURCES.get(source),
                                candidates={pa.BOUNDARY_SOURCES[k]: v for k, v in counts.items()}),
                  bundle=src.meta.get('bundle'), capability=src.meta.get('capability'),
                  frames=[], warnings={},
                  windows=[window_info(src, w) for w in sorted(src.window_rows)])
    analysed = set(wids)
    for info in result['windows']:
        info['analysed'] = info['win'] in analysed
        info['frames'] = per_window.get(info['win'], {}).get(source) if source else None
    if source is None:
        result['layer_summary'] = {}
        return result
    todo = [w for w in wids if per_window.get(w, {}).get(source)]
    ident = src.identity_for(todo)
    warnings = Counter()
    symbols = pa.Symbolizer([], None, warnings)
    done = 0
    for wid, cols, lo, hi in src.iter_window_rows(todo):
        threads, host_threads = ident[wid]
        win = build_window(src, wid, cols, lo, hi, threads, host_threads, keep=keep)
        quality = win.quality()
        # delivery and `partial` come from the window rows themselves: with a kind filter the records
        # received by the analyzer are fewer than declared by construction, which says nothing about loss
        wrows = {layer: r for layer, r in src.window_rows[wid].items() if r['declared'] >= 0}
        incomplete = any(r['state'] != 'complete' for r in wrows.values())
        index = pa.WindowIndex(win)
        cuts = pa.sampled_frames(index, source)
        gpu = pa.GpuIndex(index)
        gpu.conn_bridge = pa.vtest_bridge(gpu)
        host = pa.collect_host(index)
        waits = pa.collect_waits(index)
        tokens = pa.collect_tokens(index)
        for frame in cuts:
            row = pa.per_frame(index, gpu, host, waits, tokens, frame, None, symbols, None)
            row['boundary_source'] = frame.source
            row['delivery'] = {layer: dict(received=wrows[layer]['received'], declared=wrows[layer]['declared'],
                                           dropped=wrows[layer]['dropped'],
                                           complete=wrows[layer]['state'] == 'complete')
                               for layer in quality if layer in wrows}
            row['partial'] = incomplete
            row['coverage'] = {
                layer: None if layer not in win.layer_headers else round(
                    max(0, min(frame.end, win.layer_headers[layer]['retained_t1']) - frame.start)
                    / (frame.end - frame.start), 4)
                for layer in LAYERS}
            result['frames'].append(compact_frame(row))
        done += 1
        if done % 10 == 0:
            log(f'  {done}/{len(todo)} windows, {len(result["frames"])} frames')
    result['warnings'] = dict(warnings)
    result['layer_summary'] = pa.layer_summary(result['frames'])
    result['kind_counts'] = kind_counts(src)
    result['kinds_present'] = kinds_by_layer_names(result['kind_counts'])
    return result


def ring_costs(path, wids=None):
    """Venus ring command cost per opcode: {opcode: [count, total_ns, recorded, summarized, recorded_ns]}.

    Individual VIRGL_RING_CMD records plus, where the build emits them, the short-command
    VIRGL_RING_CMD_SUMMARY records (a=opcode, b=count, c=sum ns). Nested commands are reported
    separately because they are inclusive of their parent. Also returns which of the kinds
    were present, so a caller can tell whether the two sides count the same population.
    """
    src = Source(path)
    out = dict(cmd={}, nested={}, kinds={}, windows=0)
    want = {}
    for li, numbers in enumerate(src.kind_numbers):
        for name in ('VIRGL_RING_CMD', 'VIRGL_RING_NESTED_CMD', 'VIRGL_RING_CMD_SUMMARY',
                     'VIRGL_RING_NESTED_CMD_SUMMARY'):
            if name in numbers:
                want[li, numbers[name]] = name
    if wids is not None:
        wids = set(wids)
    for seg in src.store.segments():
        cols = {c: src.store.segment_column(seg, c) for c in ('win', 'layer', 'kind', 'dur', 'a', 'b', 'c')}
        for i, (li, k) in enumerate(zip(cols['layer'], cols['kind'])):
            name = want.get((li, k))
            if name is None or (wids is not None and cols['win'][i] not in wids):
                continue
            out['kinds'][name] = out['kinds'].get(name, 0) + 1
            table = out['nested' if 'NESTED' in name else 'cmd']
            if name.endswith('_SUMMARY'):
                row = table.setdefault(cols['a'][i], [0, 0, 0, 0, 0])
                row[0] += cols['b'][i]
                row[1] += cols['c'][i]
                row[3] += cols['b'][i]      # summarized (short) commands
            else:
                row = table.setdefault(cols['c'][i] & 0xffffffff, [0, 0, 0, 0, 0])
                row[0] += 1
                row[1] += cols['dur'][i]
                row[2] += 1                 # individually recorded commands
                row[4] += cols['dur'][i]
    out['cmd'] = {str(k): v for k, v in out['cmd'].items()}
    out['nested'] = {str(k): v for k, v in out['nested'].items()}
    return out


# ------------------------------------------------------------------ SVG

def _q(values, q):
    values = sorted(values)
    if not values:
        return None
    pos = (len(values) - 1) * q
    lo = int(math.floor(pos))
    hi = min(lo + 1, len(values) - 1)
    return values[lo] + (values[hi] - values[lo]) * (pos - lo)


def column_values(frames):
    """{column: [value per frame]} with None where the frame did not observe the column."""
    return {name: [get(f) for f in frames] for name, get in pa.LAYER_COLUMNS}


def recorded_columns(kinds_present):
    """{column: True/False} from the kind families seen in the session (None = unknown)."""
    if kinds_present is None:
        return {name: None for name in FRAME_COLUMNS}
    present = set(kinds_present)
    return {name: bool(L.column_kinds(name, present)) if name in L.COLUMN_KINDS else True
            for name in FRAME_COLUMNS}


class Svg:
    def __init__(self, width, height):
        self.w, self.h = width, height
        self.parts = []

    def add(self, text):
        self.parts.append(text)

    def rect(self, x, y, w, h, fill, title=None, stroke=None, opacity=None):
        extra = (f' stroke="{stroke}" stroke-width="0.5"' if stroke else '') + \
                (f' fill-opacity="{opacity}"' if opacity is not None else '')
        body = f'<title>{escape(title)}</title>' if title else ''
        self.add(f'<rect x="{x:.2f}" y="{y:.2f}" width="{max(w, 0):.2f}" height="{max(h, 0):.2f}" '
                 f'fill="{fill}"{extra}>{body}</rect>')

    def line(self, x1, y1, x2, y2, color='#888', width=1, dash=None):
        d = f' stroke-dasharray="{dash}"' if dash else ''
        self.add(f'<line x1="{x1:.2f}" y1="{y1:.2f}" x2="{x2:.2f}" y2="{y2:.2f}" '
                 f'stroke="{color}" stroke-width="{width}"{d}/>')

    def text(self, x, y, s, size=11, anchor='start', color='#222', weight=None):
        w = f' font-weight="{weight}"' if weight else ''
        self.add(f'<text x="{x:.2f}" y="{y:.2f}" font-size="{size}" text-anchor="{anchor}" '
                 f'fill="{color}" font-family="DejaVu Sans, Verdana, sans-serif"{w}>{escape(str(s))}</text>')

    def circle(self, x, y, r, fill):
        self.add(f'<circle cx="{x:.2f}" cy="{y:.2f}" r="{r}" fill="{fill}"/>')

    def tostring(self):
        return (f'<svg xmlns="http://www.w3.org/2000/svg" width="{self.w}" height="{self.h}" '
                f'viewBox="0 0 {self.w} {self.h}"><rect width="100%" height="100%" fill="white"/>'
                + ''.join(self.parts) + '</svg>\n')


def _fmt(v):
    return '-' if v is None else f'{v:.3f}'


def render_svg(result):
    frames = result['frames']
    wins = result['windows']
    t_origin = min((w['t0'] for w in wins), default=0)
    t_end = max((w['t1'] for w in wins), default=t_origin + 1)
    span_s = max((t_end - t_origin) / NS_S, 1e-9)
    left, right, width = 70, 30, 1500
    plot_w = width - left - right
    columns = column_values(frames)
    recorded = recorded_columns(result.get('kinds_present'))
    rows_dist = [name for name in FRAME_COLUMNS if name != 'frame']
    h_title, h_bars, h_cov, h_win = 78, 320, 74, 46
    h_dist = 26 * len(rows_dist) + 60
    height = h_title + h_bars + h_cov + h_win + h_dist + 70
    svg = Svg(width, height)
    b = result.get('bundle') or {}
    svg.text(left, 22, f'frames: {result["run"]} / {result["session_id"]}', 16, weight='bold')
    svg.text(left, 40, f'kernel {b.get("kernel")}  frontend {b.get("frontend")}  boundary family: '
             f'{result["boundary"]["source"] or "UNAVAILABLE"}  candidates {result["boundary"]["candidates"]}',
             11)
    svg.text(left, 55, f'{len(frames)} frames from {result["windows_analysed"]} analysed windows '
             f'(of {result["windows_candidate"]} with core data, {result["windows_total"]} windows in session); '
             f'session {span_s:.1f} s'
             + (f'; kinds restricted to {len(result["kind_filter"])} common kinds'
                if result.get('kind_filter') is not None else ''), 11)
    svg.text(left, 70, 'Bars stack each layer\'s wall-clock union inside the frame. Layers overlap, so a bar can '
             'exceed the frame time (black dot). A layer with no span in the frame adds nothing.', 10, color='#555')
    if not frames:
        svg.text(left, h_title + 40, 'No present-boundary frame interval in any analysed window.', 13)
        return svg.tostring()
    # --- panel A: stacked bars
    y0 = h_title + 10
    ph = h_bars - 40
    totals = []
    for f in frames:
        u = f['layers']['wall_union_ms']
        totals.append(sum(u[l] or 0 for l in L.STACK))
    ymax = max(_q([f['scanout_ms'] for f in frames], 0.95) * 1.6,
               _q(totals, 0.9) * 1.1, 1.0)

    def sy(v):
        return y0 + ph - min(v, ymax) / ymax * ph

    def sx(t):
        return left + (t - t_origin) / NS_S / span_s * plot_w

    svg.text(left, y0 - 2, 'ms per frame', 10, color='#555')
    step = 10 ** math.floor(math.log10(ymax / 4))
    for mult in (1, 2, 5, 10):
        if ymax / (step * mult) <= 6:
            step *= mult
            break
    v = 0.0
    while v <= ymax:
        svg.line(left, sy(v), left + plot_w, sy(v), '#e4e4e4')
        svg.text(left - 4, sy(v) + 3, f'{v:g}', 9, 'end', '#666')
        v += step
    for f in frames:
        x = sx(f['t0'])
        bw = max(1.2, (f['t1'] - f['t0']) / NS_S / span_s * plot_w)
        u = f['layers']['wall_union_ms']
        y = ph + y0
        tip = (f'window {f["window"]} scanout {f["scanout"]} frame {f["scanout_ms"]} ms; ' +
               ', '.join(f'{l} {_fmt(u[l])}' for l in L.STACK))
        base = 0.0
        for layer in L.STACK:
            val = u[layer]
            if not val:
                continue
            top = min(base + val, ymax)
            if top > base:
                svg.rect(x, sy(top), bw, sy(base) - sy(top), L.COLORS[layer],
                         title=tip if layer == L.STACK[0] else None)
            base += val
            if base > ymax:
                break
        if base > ymax:
            svg.add(f'<polygon points="{x:.1f},{y0 + 6} {x + 3:.1f},{y0} {x + 6:.1f},{y0 + 6}" fill="#c00"/>')
        svg.circle(x + bw / 2, sy(f['scanout_ms']), 1.3, '#000')
    svg.line(left, y0 + ph, left + plot_w, y0 + ph, '#444')
    tick = next(s for s in (1, 2, 5, 10, 20, 30, 60, 120, 300, 600, 1200, 3600)
                if span_s / s <= 24 or s == 3600)
    for i in range(int(span_s // tick) + 1):
        ts = i * tick
        svg.line(left + ts / span_s * plot_w, y0 + ph, left + ts / span_s * plot_w, y0 + ph + 4, '#444')
        svg.text(left + ts / span_s * plot_w, y0 + ph + 16, f'{ts:g} s', 9, 'middle', '#444')
    # legend
    lx = left
    for layer in L.STACK:
        svg.rect(lx, y0 + ph + 24, 10, 10, L.COLORS[layer])
        svg.text(lx + 14, y0 + ph + 33, layer, 10)
        lx += 14 + 7 * len(layer) + 18
    svg.circle(lx + 4, y0 + ph + 29, 3, '#000')
    svg.text(lx + 12, y0 + ph + 33, 'frame time (scanout interval)', 10)
    svg.add(f'<polygon points="{lx + 190},{y0 + ph + 35} {lx + 193},{y0 + ph + 26} {lx + 196},{y0 + ph + 35}" fill="#c00"/>')
    svg.text(lx + 202, y0 + ph + 33, f'clipped at {ymax:.1f} ms', 10)
    # --- panel B: coverage marks per frame
    cy = h_title + h_bars + 6
    svg.text(left - 6, cy + 9, 'core', 9, 'end')
    svg.text(left - 6, cy + 21, 'gpud', 9, 'end')
    svg.text(left - 6, cy + 33, 'comp', 9, 'end')
    svg.text(left - 6, cy + 45, 'delivery', 9, 'end')
    for f in frames:
        x = sx(f['t0'])
        bw = max(1.2, (f['t1'] - f['t0']) / NS_S / span_s * plot_w)
        for i, layer in enumerate(LAYERS):
            cov = f['coverage'].get(layer)
            if cov is None:
                color = '#bbbbbb'
            elif cov >= 0.999:
                color = '#59a14f'
            elif cov > 0:
                color = '#f28e2b'
            else:
                color = '#e15759'
            svg.rect(x, cy + i * 12, bw, 10, color,
                     title=f'{layer} coverage {"-" if cov is None else f"{cov * 100:.0f}%"}'
                     if i == 0 else None)
        svg.rect(x, cy + 36, bw, 10, '#e15759' if f['partial'] else '#59a14f',
                 title='a layer window arrived incomplete' if f['partial'] else None)
    svg.text(left, cy + 62, 'coverage: green = layer retained for the whole frame, orange = partly (records lost '
             'or cut), grey = no window header for the layer, red = none; delivery red = a layer window '
             'arrived incomplete (PART).', 9, color='#555')
    # --- panel C: window states over the whole session
    wy = h_title + h_bars + h_cov + 8
    svg.text(left - 6, wy + 9, 'windows', 9, 'end')
    for info in wins:
        x = sx(info['t0'])
        bw = max(0.8, (info['t1'] - info['t0']) / NS_S / span_s * plot_w)
        worst = worst_state(info['states'].values())
        color = STATE_COLORS.get(worst, '#999')
        svg.rect(x, wy, bw, 10, color, opacity=1.0 if info['analysed'] else 0.35,
                 title=f'window {info["win"]}: {info["states"]}; frames {info["frames"]}'
                 + ('' if info['analysed'] else ' (not analysed: stride)'))
    svg.text(left, wy + 26, 'every window of the session: green complete, yellow partial-lap, orange '
             'partial-live, red partial-unexplained; pale = not analysed (window stride).', 9, color='#555')
    svg.text(left, wy + 38, 'Gated or absent kinds are "not recorded", never zero.', 9, color='#555')
    # --- panel D: per-layer distributions
    dy = h_title + h_bars + h_cov + h_win + 20
    svg.text(left, dy - 6, 'per-layer distribution over frames (box p25-p75, whiskers p5-p95, tick = max, '
             'bar = p50); n = frames that observed the column', 11, weight='bold')
    caps = [_q([v for v in vals if v is not None], 0.99) for vals in columns.values()]
    xmax = max([c for c in caps if c] + [1.0])
    x_lab, x0, x1 = left, left + 110, left + plot_w - 330

    def dx(v):
        return x0 + min(v, xmax) / xmax * (x1 - x0)

    for i in range(0, 5):
        gx = x0 + (x1 - x0) * i / 4
        svg.line(gx, dy, gx, dy + 26 * len(rows_dist), '#eeeeee')
        svg.text(gx, dy + 26 * len(rows_dist) + 12, f'{xmax * i / 4:.1f} ms', 9, 'middle', '#666')
    for r, name in enumerate(rows_dist):
        y = dy + r * 26
        vals = [v for v in columns[name] if v is not None]
        layer = L.COLUMN_LAYER.get(name)
        color = L.COLORS.get(layer, '#888')
        svg.text(x_lab, y + 15, name, 11)
        if not vals:
            cap = (result.get('capability') or {}).get('pf_targets')
            if name in TARGET_COLUMNS:
                note = f'not recorded: no core-profiled target thread in any frame (pf_targets={cap})'
            elif recorded.get(name) is False:
                note = 'not recorded in this session (no record of any feeding kind family)'
            else:
                note = 'not observed in any analysed frame'
            svg.text(x0 + 4, y + 15, note, 10, color='#999')
            continue
        p5, p25, p50, p75, p95 = (_q(vals, q) for q in (.05, .25, .5, .75, .95))
        svg.line(dx(p5), y + 10, dx(p95), y + 10, color, 1.5)
        svg.rect(dx(p25), y + 3, max(dx(p75) - dx(p25), 1), 14, color, opacity=0.55, stroke=color)
        svg.line(dx(p50), y + 2, dx(p50), y + 18, '#000', 2)
        svg.line(dx(max(vals)), y + 5, dx(max(vals)), y + 15, color, 2)
        if max(vals) > xmax:
            svg.text(x1 + 3, y + 14, '>', 10, color='#c00')
        svg.text(x1 + 18, y + 14,
                 f'p50 {p50:.3f}  p95 {p95:.3f}  max {max(vals):.3f}  n={len(vals)}/{len(frames)}', 10)
    svg.text(left, height - 12, 'Source: pfview store, pf_analyze span/layer logic (LAYER_SPAN_PREFIXES, wall-clock '
             'union). Run ' + escape(result['run']), 9, color='#777')
    return svg.tostring()


def table_text(result):
    """The text analyzer's per-frame layer table for this result (pf_analyze printing code)."""
    import io
    from contextlib import redirect_stdout
    report = dict(frames=result['frames'], boundary=result['boundary'])
    buf = io.StringIO()
    with redirect_stdout(buf):
        pa.print_layer_table(report)
        pa.print_layer_summary(dict(frames=result['frames']))
    return buf.getvalue()


def write_outputs(result, outdir, with_table=True):
    os.makedirs(outdir, exist_ok=True)
    written = []
    with open(os.path.join(outdir, 'frames.svg'), 'w') as f:
        f.write(render_svg(result))
    written.append('frames.svg')
    with open(os.path.join(outdir, 'frames.json'), 'w') as f:
        json.dump(result, f, separators=(',', ':'))
    written.append('frames.json')
    if with_table:
        with open(os.path.join(outdir, 'frames.txt'), 'w') as f:
            f.write(table_text(result))
        written.append('frames.txt')
    return written


def run(spec, root, outdir):
    """viewspec entry point: frames of ONE session; returns the basenames written."""
    from . import viewspec
    sess = spec['sessions'][0]
    path = viewspec.store_dir(root, sess['run'], sess['session_id'])
    t0, t1 = viewspec.resolve_interval(spec, path)
    rng = viewspec.window_range(path, t0, t1)
    if rng is None:
        raise viewspec.SpecError(f'no windows in [{t0}, {t1})')
    opts = spec.get('options', {}).get('frames', {})
    result = compute(path, rng[0], rng[1], max_windows=opts.get('max_windows', DEFAULT_MAX_WINDOWS))
    return write_outputs(result, outdir)
