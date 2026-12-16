"""Text report: where the time went, the event list and the coverage, per interval.

    run(spec, root, outdir) -> ['report.txt']

One section for the whole session and, when the view-spec interval is narrower, one for that interval.
Every number states its estimator: the pf records are 125 ms windows every ~4 s (about 3% of wall time), so a
total is a sample total and the "est." columns scale it by (interval length / sampled wall time of the layer).
Only windows whose state for the layer is `complete` feed the tables; partial windows (lap / live /
unexplained) are counted in the coverage section and in the `all windows` record column, never in the estimates.
"""

import os
from collections import defaultdict

from . import blkwlog, viewspec
from .aggregate import (NOISE_CLASSES, NS, STATE_COMPLETE, STATE_ORDER, Agg, SeriesSet, clip_pieces, subsystem_of, pa)
from .overview import frame_traces, Ctx, drop_share, extend_to_events
from .store import LAYER_NAMES, Store

SPAN_EXCLUDE = ('THR_CPU', 'THR_CPU_COVERAGE')     # their dur is the sampling interval, not work
TOP_PROCS = 30
TOP_KINDS = 40
LAP_MERGE_NS = 10 * NS
GAUGE_COLUMNS = tuple(n for s in pa.GAUGE_SETS for n in s)
GAUGE_ROWS = 60


def secs(ns, digits=3):
    return f'{ns / NS:.{digits}f}'


def table(header, rows, aligns=None):
    cols = [header] + [[str(c) for c in r] for r in rows]
    widths = [max(len(r[i]) for r in cols) for i in range(len(header))]
    aligns = aligns or ['<'] * len(header)
    out = []
    for n, r in enumerate(cols):
        out.append('  ' + '  '.join(f'{c:{a}{w}}' for c, a, w in zip(r, aligns, widths)).rstrip())
        if n == 0:
            out.append('  ' + '  '.join('-' * w for w in widths))
    return out


def not_recorded_layers(meta):
    caps = (meta.get('capability') or {}).get('layers') or {}
    return {k: v for k, v in caps.items() if v != 'on'}


class Report:
    def __init__(self, agg, S):
        self.agg = agg
        self.S = S
        self.meta = agg.meta

    # -- sections --------------------------------------------------------------------------------------------
    def header(self):
        m, a = self.meta, self.agg
        b = m.get('bundle') or {}
        caps = m.get('capability') or {}
        layers = caps.get('layers') or {}
        out = [f'pfview report: {a.run} / {a.session_id}', '=' * 78,
               f'store schema {m.get("schema")}, {a.records:,} records, {len(a.windows)} windows, '
               f'{m.get("counts", {}).get("points", 0):,} series points, source kind {m.get("sources", {}).get("kind")}',
               f'end: {m.get("end_class")} ' + ' | '.join((m.get('sources') or {}).get('end_evidence', [])),
               f'bundle: kernel {b.get("kernel")} frontend {b.get("frontend")} launcher {b.get("launcher")} '
               f'(verified={b.get("verified")})',
               f'guest time span of the windows: {secs(a.t_min)} .. {secs(a.t_max)} s ({secs(a.t_max - a.t_min, 1)} s)',
               '', 'capability matrix (a layer that is not "on" is NOT RECORDED, its counts are unknown, never zero):']
        for k in sorted(layers):
            out.append(f'  {k:6} {layers[k]}' + ('' if layers[k] == 'on' else '   -> not recorded'))
        for k in ('cmdline_pf', 'pf_targets', 'venus_profile', 'hcpu_start_rc', 'hcpu_stopped_errno'):
            if caps.get(k) is not None:
                out.append(f'  {k}: {caps[k]}')
        present = {l for w in a.windows for l in w['layers']}
        for layer in LAYER_NAMES:
            if layer not in present:
                out.append(f'  {layer}: no windows in this store -> not recorded')
        out += ['', 'estimator:',
                '  * records exist only inside 125 ms windows that the producer opens about every 4 s; a total over',
                '    those windows is a SAMPLE total (about 3% of wall time).',
                '  * "est." = sampled value x (interval length / sampled wall time of the layer); it assumes the sampled',
                '    windows are representative, and 4 s periodic sampling can alias with periodic activity.',
                '  * only windows in state `complete` for the layer are used; partial windows (partial-lap = client lapped,',
                '    lines lost; partial-live = cut by the end of the stream; partial-unexplained) are excluded and listed',
                '    under coverage.  Zero is reported only for a complete window that has no such record.',
                '  * CPU per process = sum of THR_CPU.b (CPU ns since the previous tick); guest processes are grouped',
                '    by guest tgid, host threads by layer and thread name (idle_host/N merged).',
                '  * span time = sum of record durations; spans of different threads overlap, so it is thread-time and can',
                '    exceed wall time.  THR_CPU / THR_CPU_COVERAGE durations are sampling intervals and are not summed.',
                '']
        return out

    def coverage(self, wins, t0, t1):
        a = self.agg
        out = ['COVERAGE']
        span = (t1 - t0)
        rows = []
        for layer in LAYER_NAMES:
            ws = [w for w in wins if layer in w['layers']]
            if not ws:
                rows.append([layer, 0, '-', '-', '-', '-', '-', 'not recorded', '-', '-'])
                continue
            st = defaultdict(int)
            decl = recv = drop = 0
            for w in ws:
                r = w['layers'][layer]
                st[r['state']] += 1
                if isinstance(r['declared'], int) and r['declared'] > 0:
                    decl += r['declared']
                    recv += r['received']
                    drop += r['dropped']
            used = sum(w['t1'] - w['t0'] for w in ws if w['layers'][layer]['state'] == STATE_COMPLETE)
            rows.append([layer, len(ws)] + [st.get(s, 0) for s in STATE_ORDER] +
                        [f'{decl:,}', f'{drop:,} ({drop_share(drop, decl) * 100:.2f}%)' if decl + drop else '-', f'{used / NS:.2f}'])
        out += table(['layer', 'windows', 'complete', 'partial-live', 'partial-lap', 'partial-unexpl', 'declared rec',
                      'dropped rec (share)', 'sampled s used'], [r[:9] for r in rows], ['<'] + ['>'] * 8)
        laps = [e for e in a.events if e[2] == 'lap' and t0 <= e[0] < t1]
        lost = 0
        for e in laps:
            tok = e[4].split('lost ')
            if len(tok) > 1:
                try:
                    lost += int(tok[1].split()[0])
                except ValueError:
                    pass
        out.append(f'  lap notices in interval: {len(laps)} (lines lost reported by them: {lost})')
        if laps:
            runs = []
            for e in sorted(laps):
                if runs and e[0] - runs[-1][1] <= LAP_MERGE_NS:
                    runs[-1][1] = e[0]
                    runs[-1][2] += 1
                else:
                    runs.append([e[0], e[0], 1])
            out.append(f'  lap bursts (notices closer than {LAP_MERGE_NS // NS} s merged): {len(runs)}')
            for lo, hi, n in runs[:25]:
                out.append(f'    {secs(lo, 1)} .. {secs(hi, 1)} s  {n} notices')
            if len(runs) > 25:
                out.append(f'    ... {len(runs) - 25} more bursts (events.tsv class lap has all notices)')
        sampled = sum(w['t1'] - w['t0'] for w in wins)
        out.append(f'  all windows in interval: {len(wins)}; interval {secs(span, 1)} s; '
                   f'sampled wall time (any layer, partial included) {sampled / NS:.2f} s '
                   f'({sampled / span * 100:.2f}% of the interval)' if span else '')
        gaps = []
        prev = None
        for w in sorted(wins, key=lambda w: w['t0']):
            if prev is not None and w['t0'] - prev['t0'] > 1.6 * a.cadence_ns:
                gaps.append((prev['t1'], w['t0']))
            prev = w
        out.append(f'  holes in the window sequence (> 1.6 x {a.cadence_ns / NS:.3g} s start to start): {len(gaps)}')
        for g0, g1 in gaps[:15]:
            out.append(f'    {secs(g0, 1)} .. {secs(g1, 1)} s ({(g1 - g0) / NS:.1f} s without a window)')
        if len(gaps) > 15:
            out.append(f'    ... {len(gaps) - 15} more')
        return out

    def scale(self, wins, layer, t0, t1):
        used = sum(w['t1'] - w['t0'] for w in wins if layer in w['layers'] and w['layers'][layer]['state'] == STATE_COMPLETE)
        return used, ((t1 - t0) / used if used else None)

    def per_process(self, wins, t0, t1):
        a = self.agg
        out = ['CPU PER PROCESS (THR_CPU, sampled windows)']
        used_core, scale_core = self.scale(wins, 'core', t0, t1)
        tot = a.proc_cpu(wins)
        grand = sum(tot.values())
        out.append(f'  windows used: core {sum(1 for w in wins if a.layer_state(w["win"], "core") == STATE_COMPLETE)}, '
                   f'gpud {sum(1 for w in wins if a.layer_state(w["win"], "gpud") == STATE_COMPLETE)}, '
                   f'comp {sum(1 for w in wins if a.layer_state(w["win"], "comp") == STATE_COMPLETE)} complete; '
                   f'core sampled wall {used_core / NS:.2f} s; scale to interval x{scale_core:.1f}'
                   if scale_core else '  no complete core window in this interval: CPU per process not available')
        if not tot:
            return out
        rows = []
        for pk, v in sorted(tot.items(), key=lambda kv: -kv[1])[:TOP_PROCS]:
            layer = 'core' if pk[0] == 'g' else pk[1]
            used, sc = self.scale(wins, layer, t0, t1)
            rows.append([a.proc_label(pk), f'{v / 1e9:.3f}', f'{v / grand * 100:.1f}%',
                         f'{v / used:.2f}' if used else '-', f'{v * sc / 1e9:.1f}' if sc else '-',
                         'guest' if pk[0] == 'g' else 'host ' + pk[1]])
        out += table(['process', 'sampled CPU s', 'share', 'mean cores', 'est. CPU s / interval', 'kind'], rows,
                     ['<', '>', '>', '>', '>', '<'])
        if len(tot) > TOP_PROCS:
            rest = sum(sorted(tot.values(), reverse=True)[TOP_PROCS:])
            out.append(f'  ... {len(tot) - TOP_PROCS} more processes, {rest / 1e9:.3f} sampled CPU s together '
                       f'({rest / grand * 100:.1f}%)')
        guest = sum(v for pk, v in tot.items() if pk[0] == 'g')
        out.append(f'  guest processes {guest / 1e9:.3f} s ({guest / grand * 100:.1f}%), '
                   f'host threads {(grand - guest) / 1e9:.3f} s ({(grand - guest) / grand * 100:.1f}%); '
                   f'total {grand / 1e9:.3f} sampled CPU s')
        ident = a.cpu_ident
        itot = sum(ident.values()) or 1
        names = ('exact', 'inferred', 'ambiguous', 'not-thread-attributable', 'unresolved')
        out.append('  identity of the THR_CPU rows (whole session, CPU-weighted): ' +
                   ', '.join(f'{names[k]} {ident.get(k, 0) / itot * 100:.1f}%' for k in range(5)))
        return out

    def per_kind(self, wins, t0, t1):
        a = self.agg
        win_ids = {w['win'] for w in wins}
        usable = {}
        for w in wins:
            for layer, row in w['layers'].items():
                usable[(w['win'], LAYER_NAMES.index(layer))] = row['state'] == STATE_COMPLETE
        n_used = defaultdict(int)
        n_all = defaultdict(int)
        dur = defaultdict(int)
        for (win, li, k), n in a.cnt.items():
            if win not in win_ids:
                continue
            n_all[(li, k)] += n
            if usable.get((win, li)):
                n_used[(li, k)] += n
        for (win, li, k), d in a.dsum.items():
            if win in win_ids and usable.get((win, li)):
                dur[(li, k)] += d
        sampled = {li: sum(w['t1'] - w['t0'] for w in wins if LAYER_NAMES[li] in w['layers'] and usable.get((w['win'], li)))
                   for li in range(3)}
        total_span = sum(d for (li, k), d in dur.items() if a.kind_names.get((li, k)) not in SPAN_EXCLUDE)
        out = ['SPAN TIME PER KIND (sampled windows; thread-time, overlapping spans add up)']
        rows = []
        ranked = sorted(((d, key) for key, d in dur.items() if a.kind_names.get(key) not in SPAN_EXCLUDE), reverse=True)
        for d, (li, k) in ranked[:TOP_KINDS]:
            n = n_used[(li, k)]
            sc = (t1 - t0) / sampled[li] if sampled[li] else None
            rows.append([LAYER_NAMES[li], a.kind_names.get((li, k), f'kind{k}'), f'{n:,}', f'{n_all[(li, k)]:,}',
                         f'{d / 1e6:.1f}', f'{d / n / 1e3:.1f}' if n else '-', f'{d / total_span * 100:.1f}%' if total_span else '-',
                         f'{d * sc / 1e9:.1f}' if sc else '-'])
        out += table(['layer', 'kind', 'records', 'all windows', 'span ms', 'mean us', 'share', 'est. span s / interval'],
                     rows, ['<', '<', '>', '>', '>', '>', '>', '>'])
        if len(ranked) > TOP_KINDS:
            rest = sum(d for d, _ in ranked[TOP_KINDS:])
            out.append(f'  ... {len(ranked) - TOP_KINDS} more kinds with spans, {rest / 1e6:.1f} ms together')
        out.append(f'  total span time over ranked kinds: {total_span / 1e6:.1f} ms in the sampled windows '
                   f'(core {sampled[0] / NS:.2f} s, gpud {sampled[1] / NS:.2f} s, comp {sampled[2] / NS:.2f} s of window wall time)')
        # per subsystem
        sub_n, sub_all, sub_d, sub_kinds = defaultdict(int), defaultdict(int), defaultdict(int), defaultdict(set)
        for (li, k), n in n_all.items():
            name = a.kind_names.get((li, k), f'kind{k}')
            sub = subsystem_of(name)
            sub_all[sub] += n
            sub_n[sub] += n_used.get((li, k), 0)
            sub_kinds[sub].add(name)
            if name not in SPAN_EXCLUDE:
                sub_d[sub] += dur.get((li, k), 0)
        out += ['', 'SPAN TIME PER SUBSYSTEM (kind-name prefix groups; sampled windows)']
        rows = []
        for sub in sorted(sub_all, key=lambda s: -sub_d[s]):
            rows.append([sub, len(sub_kinds[sub]), f'{sub_n[sub]:,}', f'{sub_all[sub]:,}', f'{sub_d[sub] / 1e6:.1f}',
                         f'{sub_d[sub] / total_span * 100:.1f}%' if total_span else '-'])
        caps = not_recorded_layers(self.meta)
        for lname in ('hcpu', 'radv', 'venus'):
            if lname in caps:
                rows.append([f'{lname}', '-', 'not recorded', 'not recorded', 'not recorded', f'({caps[lname]})'])
        out += table(['subsystem', 'kinds seen', 'records', 'all windows', 'span ms', 'share'], rows,
                     ['<', '>', '>', '>', '>', '>'])
        # text-series based subsystem facts
        return out

    def gauges(self, wins, t0, t1):
        """INFRA_GAUGE (pf P1): the core's state at each window open and close, one row per window (`open>close`)."""
        a = self.agg
        rows = []
        for w in wins:
            g = a.gauge.get(w['win'])
            if not g:
                continue
            row = [w['win'], secs(w['t0'])]
            for name in GAUGE_COLUMNS:
                o, c = g.get('open', {}).get(name), g.get('close', {}).get(name)
                row.append(f'{"-" if o is None else o}>{"-" if c is None else c}')
            rows.append(row)
        if not rows:
            return []
        out = ['CORE GAUGES AT WINDOW OPEN > CLOSE (INFRA_GAUGE; 32-bit state values, "-" = that edge was not recorded)']
        out += table(['win', 't s'] + list(GAUGE_COLUMNS), rows[:GAUGE_ROWS], ['>'] * (2 + len(GAUGE_COLUMNS)))
        if len(rows) > GAUGE_ROWS:
            out.append(f'  ... {len(rows) - GAUGE_ROWS} more windows')
        return out

    def frames(self, t0, t1):
        a, S = self.agg, self.S
        ctx = Ctx(a, S, t0, t1, (self.meta.get('capability') or {}).get('layers') or {})
        traces = frame_traces(ctx)
        S.load([sid for t in traces for sid in t.needs])
        out = ['FRAME SERIES (frames per second; time-weighted over intervals that have data)']
        rows = []
        for tr in traces:
            pieces = [p for p in clip_pieces(tr.build(ctx), t0, t1) if p[2] is not None]
            if not pieces:
                reason = 'not recorded' if tr.layer and (self.meta.get('capability') or {}).get('layers', {}).get(tr.layer) not in (None, 'on') \
                    else 'no data in this session'
                rows.append([tr.name, reason, '', '', '', ''])
                continue
            w = [max(0, min(p[1], t1) - max(p[0], t0)) or 1 for p in pieces]
            tw = sum(w)
            mean = sum(p[2] * x for p, x in zip(pieces, w)) / tw
            vals = sorted(p[2] for p in pieces)
            rows.append([tr.name, f'{len(pieces)}', f'{mean:.1f}', f'{vals[len(vals) // 2]:.1f}', f'{vals[0]:.1f} .. {vals[-1]:.1f}',
                         f'{(t1 - t0 and sum(w) / (t1 - t0) * 100):.0f}%'])
        out += table(['series', 'intervals', 'mean fps', 'median', 'min .. max', 'axis with data'], rows,
                     ['<', '>', '>', '>', '>', '>'])
        runs = a.frame_gap_runs(a.windows_in(t0, t1))
        out.append(f'  frame gaps = runs of >= 2 consecutive sampled core windows (>= 1 complete) with zero kwin DRM_ATOMIC '
                   f'records: {len(runs)}')
        out.append(f'    sampled: first zero window start .. last zero window end; possible: the stall edges lie between '
                   f'the neighbouring non-zero windows (one ~{a.cadence_ns / NS:.3g} s sampling period each side).')
        out.append('    A zero run cannot tell a freeze from an idle desktop by itself; a zero inside a partial window is '
                   'consistent with the stall and does not end a run.')
        for lo, hi, n, nc, olo, ohi in runs:
            out.append(f'    sampled {secs(lo, 1)} .. {secs(hi, 1)} s  ({(hi - lo) / NS:.1f} s, {n} windows, {nc} complete)'
                       f'   possible {secs(olo, 1)} .. {secs(ohi, 1)} s')
        return out

    def ring(self, wins, t0, t1):
        a = self.agg
        k = a.kind_ids.get((1, 'VIRGL_RING_BATCH'))
        if k is None:
            return []
        usable = [w for w in wins if a.layer_state(w['win'], 'gpud') == STATE_COMPLETE]
        if not usable:
            return ['GPUD VENUS RING', '  no complete gpud window']
        sat = [w for w in usable if a.dsum.get((w['win'], 1, k), 0) / (w['t1'] - w['t0']) >= 0.9]
        full = [w for w in usable if (a.ring.get(w['win']) or [0])[0] >= 130000]
        out = ['GPUD VENUS RING (VIRGL_RING_BATCH records)',
               f'  usable gpud windows {len(usable)}; batch span >= 90% of the window: {len(sat)} '
               f'({len(sat) / len(usable) * 100:.1f}%); largest batch >= 130000 bytes (ring ~128 KiB): {len(full)}']
        if sat:
            runs = []
            for w in sat:
                if runs and w['t0'] - runs[-1][1] <= 1.6 * a.cadence_ns:
                    runs[-1][1], runs[-1][2] = w['t1'], runs[-1][2] + 1
                else:
                    runs.append([w['t0'], w['t1'], 1])
            for lo, hi, n in runs[:20]:
                out.append(f'    saturated {secs(lo, 1)} .. {secs(hi, 1)} s ({n} windows)')
            if len(runs) > 20:
                out.append(f'    ... {len(runs) - 20} more runs')
        return out

    def events(self, t0, t1):
        a = self.agg
        evs = sorted(e for e in a.events if t0 <= e[0] < t1)
        by = defaultdict(int)
        for e in evs:
            by[e[2]] += 1
        out = ['EVENTS', '  counts by class: ' + ', '.join(f'{c} {n}' for c, n in sorted(by.items(), key=lambda kv: -kv[1])) if by
               else '  no events in this interval']
        listed = [e for e in evs if e[2] not in NOISE_CLASSES and e[2] != 'lap']
        out.append(f'  listed below: every class except journal, kernel (guest log lines, {by.get("journal", 0)} + '
                   f'{by.get("kernel", 0)}) and lap (see coverage): {len(listed)} events')
        for t, tsrc, cls, source, text in listed:
            out.append(f'  {secs(t)} s  {cls:14} {source:14} {text.strip()[:200]}')
        return out

    def section(self, title, t0, t1):
        a = self.agg
        wins = a.windows_in(t0, t1)
        out = ['', '#' * 78, f'# {title}: guest {secs(t0, 1)} .. {secs(t1, 1)} s ({secs(t1 - t0, 1)} s), {len(wins)} windows',
               '#' * 78, '']
        for part in (self.coverage(wins, t0, t1), self.per_process(wins, t0, t1), self.per_kind(wins, t0, t1), self.gauges(wins, t0, t1),
                     self.frames(t0, t1), self.ring(wins, t0, t1), self.events(t0, t1)):
            if part:
                out += part + ['']
        return out

    def render(self, t0, t1, spec_t0, spec_t1):
        out = self.header()
        out += self.section('WHOLE SESSION', t0, t1)
        wl = blkwlog.render(self.meta.get('blk_wlog'))     # session-wide: a host error block and the writes that touched it, whatever the view interval
        if wl:
            out += wl + ['']
        if (spec_t0, spec_t1) != (t0, t1):
            out += self.section('VIEW-SPEC INTERVAL', spec_t0, spec_t1)
        return '\n'.join(out) + '\n'


def run(spec, root, outdir):
    """Write report.txt for the (single) session of `spec`; returns the basenames written."""
    sess = spec['sessions'][0]
    path = viewspec.store_dir(root, sess['run'], sess['session_id'])
    store = Store(path)
    lo, hi = viewspec.session_bounds(path)
    t0, t1 = viewspec.resolve_interval(spec, path)
    agg = Agg(store).scan()
    S = SeriesSet(store)
    rep = Report(agg, S)
    lo, hi = extend_to_events(agg, lo, hi)
    if viewspec.is_whole_session(spec, path):
        t0, t1 = lo, hi
    text = rep.render(lo, hi, t0, t1)
    os.makedirs(outdir, exist_ok=True)
    with open(os.path.join(outdir, 'report.txt'), 'w', encoding='utf-8') as f:
        f.write(text)
    return ['report.txt']
