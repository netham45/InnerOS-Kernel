"""Per-window aggregates and series access shared by the overview and the report.

`Agg.scan(store)` reads the record columns once and keeps, per window:
  cnt[(win, layer, kind)]  record count            dsum[(win, layer, kind)]  summed span ns (dur > 0)
  cpu[win][proc_key]       THR_CPU CPU ns          ring[win] = [max batch bytes, batches]
plus the window table (state per layer, declared/dropped), the capability matrix and the events.
Nothing here extrapolates: windows are 125 ms every ~4 s and every total is a sample total; the callers
state the estimator.

`SeriesSet` indexes series/series.tsv and loads the points of the wanted series in one pass.
"""

import bisect
import re
from collections import Counter, defaultdict
from itertools import compress
import sys
from pathlib import Path

try:
    import pf_analyze as pa
except ImportError:  # run from the repo checkout without ps5/pf on sys.path
    sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
    import pf_analyze as pa

from . import families as FAM
from .store import LAYER_NAMES

NS = 1_000_000_000
UMAX = (1 << 64) - 1
ROLE_GUEST = 256
STATE_COMPLETE = 'complete'
STATE_ORDER = ('complete', 'partial-live', 'partial-lap', 'partial-unexplained')
NOISE_CLASSES = ('journal', 'kernel')

SUBSYSTEMS = (
    ('memory faults/reclaim', ('MEM_FAULT', 'MEM_FILE', 'MEM_SWAP_FAULT', 'MEM_SWAP_WAIT', 'MEM_SHMEM',
                               'MEM_RECLAIM', 'MEM_KSWAPD', 'MEM_COUNTERS')),
    ('swap io', ('MEM_SWAP_',)),
    ('blk', ('MEM_BLK_',)),
    ('gpu core', ('GPU_',)),
    ('drm/virtio', ('DRM_',)),
    ('network', ('NET_',)),
    ('irq', ('IRQ_',)),
    ('sync/wait', ('WAIT_', 'SEM_', 'FUTEX_', 'HOST_', 'WAKE_')),
    ('syscall/token', ('SYS_', 'TOKEN_')),
    ('thread/cpu', ('THR', 'PC', 'KPC', 'VMA')),
    ('gpud vtest/fence', ('GPUD_',)),
    ('gpud venus ring/virgl', ('VIRGL_',)),
    ('radv', ('RADV_',)),
    ('compositor', ('COMP_',)),
    ('hcpu', ('HCPU_',)),
    ('host heap', ('HEAP_',)),
)

# pf records of the host heap accounting (InnerOS-Frontend common/ps5log/pf_kinds_heap.h), comp layer, hcpu source; a/b/c as documented there
HEAP_KINDS = ('HEAP_TOTAL', 'HEAP_OWNER', 'HEAP_MODULE', 'HEAP_NAME', 'HEAP_THREAD', 'HEAP_SITE')


def subsystem_of(kind_name):
    for name, prefixes in SUBSYSTEMS:
        if kind_name.startswith(prefixes):
            return name
    return 'other'


class Agg:
    def __init__(self, store):
        self.store = store
        self.meta = store.meta
        self.run = store.meta.get('run', '')
        self.session_id = store.meta.get('session_id', '')
        self.strings = store.strings()
        self.kind_names = {}          # (layer_idx, kind) -> name
        self.kind_ids = {}            # (layer_idx, name) -> kind
        for lname, table in store.kinds().items():
            if lname not in LAYER_NAMES:
                continue
            li = LAYER_NAMES.index(lname)
            for kid, info in table.items():
                self.kind_names[(li, int(kid))] = info['name']
                self.kind_ids[(li, info['name'])] = int(kid)
        self._windows(store)
        self.cnt = defaultdict(int)
        self.dsum = defaultdict(int)
        self.cpu = defaultdict(lambda: defaultdict(int))
        self.cpu_ident = defaultdict(int)       # ident class -> cpu ns
        self.guest_names = defaultdict(lambda: defaultdict(int))   # tgid -> comm -> cpu ns
        self.ring = {}
        self.gauge = {}                         # win -> {'open': {name: value}, 'close': {...}} from core INFRA_GAUGE
        self.records = 0
        self.events = []

    # -- windows ---------------------------------------------------------------------------------------------
    def _windows(self, store):
        by_win = {}
        for row in store.windows():
            w = by_win.setdefault(row['win'], {'win': row['win'], 'layers': {}})
            w['layers'][row['layer']] = row
        out = []
        for w in by_win.values():
            rows = list(w['layers'].values())
            core = w['layers'].get('core') or rows[0]
            w['t0'], w['t1'] = core['t0_guest_ns'], core['t1_guest_ns']
            out.append(w)
        out.sort(key=lambda w: w['t0'])
        self.windows = out
        self.win_by_id = {w['win']: w for w in out}
        starts = [w['t0'] for w in out if 'core' in w['layers']] or [w['t0'] for w in out]
        diffs = sorted(b - a for a, b in zip(starts, starts[1:]) if b > a)
        self.cadence_ns = diffs[len(diffs) // 2] if diffs else 4 * NS
        self.t_min = out[0]['t0'] if out else 0
        self.t_max = out[-1]['t1'] if out else 0

    def layer_state(self, win, layer):
        w = self.win_by_id.get(win)
        row = w['layers'].get(layer) if w else None
        return row['state'] if row else None

    def usable(self, win, layer):
        return self.layer_state(win, layer) == STATE_COMPLETE

    def windows_in(self, t0, t1):
        """Windows whose midpoint lies in [t0, t1)."""
        return [w for w in self.windows if t0 <= (w['t0'] + w['t1']) // 2 < t1]

    def _heap_record(self, name, t, tid, a, b, c):
        """One HEAP_* record into self.heap: total [(t, live, peak, libc)], owner/module/thread/site {id: [(t, ...)]}, name {module index: text}."""
        h = self.heap
        if name == 'HEAP_TOTAL':
            h['total'].append((t, a, b, c))
        elif name == 'HEAP_OWNER':
            h['owner'][tid].append((t, a, b))
        elif name == 'HEAP_MODULE':
            h['module'][tid].append((t, a))
        elif name == 'HEAP_THREAD':
            h['thread'][tid].append((t, a, b, c & 0xffffffff))
        elif name == 'HEAP_SITE':
            h['site'][tid].append((t, c, a, b))
        elif name == 'HEAP_NAME':
            h['name'][tid] = (a.to_bytes(8, 'little') + b.to_bytes(8, 'little')).split(b'\0')[0].decode('ascii', 'replace')

    # -- record scan -----------------------------------------------------------------------------------------
    def scan(self):
        store = self.store
        thr = {li: self.kind_ids.get((li, 'THR_CPU')) for li in range(3)}
        batch = self.kind_ids.get((1, 'VIRGL_RING_BATCH'))
        gauge = self.kind_ids.get((0, 'INFRA_GAUGE'))
        heap_ids = {self.kind_ids[(2, n)]: n for n in HEAP_KINDS if (2, n) in self.kind_ids}
        self.heap = {'total': [], 'owner': defaultdict(list), 'module': defaultdict(list), 'thread': defaultdict(list), 'site': defaultdict(list),
                     'name': {}}
        sel = {k for k in list(thr.values()) + [batch, gauge] + list(heap_ids) if k is not None}
        self.thr_kind = thr
        proc_cache = {}
        for seg in store.segments():
            col = {c: store.segment_column(seg, c) for c in ('win', 'layer', 'kind', 'dur')}
            win, layer, kind, dur = col['win'], col['layer'], col['kind'], col['dur']
            n = len(win)
            self.records += n
            cnt = self.cnt
            for key, c in Counter(zip(win, layer, kind)).items():
                cnt[key] += c
            dsum = self.dsum
            for w, l, k, d in compress(zip(win, layer, kind, dur), dur):
                if d > 0:
                    dsum[(w, l, k)] += d
            hits = list(compress(range(n), map(sel.__contains__, kind)))
            if not hits:
                continue
            for c in ('a', 'b', 'c', 'tgid', 'comm', 'ident', 't', 'tid'):
                col[c] = store.segment_column(seg, c)
            a, b, c, tgid, comm, ident, tcol, tidcol = (col[x] for x in ('a', 'b', 'c', 'tgid', 'comm', 'ident', 't', 'tid'))
            strings = self.strings
            for i in hits:
                li, k = layer[i], kind[i]
                if k == thr.get(li):
                    cpu_ns = b[i]
                    if cpu_ns == UMAX:
                        continue
                    role = a[i]
                    g = (li == 0 and role == ROLE_GUEST)
                    key = (li, role == ROLE_GUEST and li == 0, tgid[i] if g else 0, comm[i])
                    pk = proc_cache.get(key)
                    if pk is None:
                        name = strings[comm[i]]
                        if g:
                            pk = ('g', tgid[i])
                        else:
                            pk = ('n', LAYER_NAMES[li], re.sub(r'[/_-]?\d+$', '/*', name) if re.search(r'\d$', name) else name)
                        proc_cache[key] = pk
                    self.cpu[win[i]][pk] += cpu_ns
                    self.cpu_ident[ident[i]] += cpu_ns
                    if pk[0] == 'g':
                        self.guest_names[pk[1]][strings[comm[i]]] += cpu_ns
                elif li == 0 and k == gauge:
                    d = pa.decode_gauge(a[i], b[i], c[i])
                    if d:
                        self.gauge.setdefault(win[i], {}).setdefault(d[0], {}).update(d[2])
                elif li == 1 and k == batch:
                    cv = c[i]
                    by = ((cv & 0xffffffff) - (cv >> 32)) & 0xffffffff
                    r = self.ring.get(win[i])
                    if r is None:
                        self.ring[win[i]] = [by, 1]
                    else:
                        if by > r[0]:
                            r[0] = by
                        r[1] += 1
                elif li == 2 and k in heap_ids:
                    self._heap_record(heap_ids[k], tcol[i], tidcol[i], a[i], b[i], c[i])
        self._labels()
        self.events = [(e['t_guest_ns'], e['t_source'], e['class'], e['source'], e['text'])
                       for e in store.events() if isinstance(e['t_guest_ns'], int)]
        return self

    def _labels(self):
        leaders = defaultdict(Counter)
        for row in self.store.identity():
            if row['gtid'] == row['tgid'] and row['tgid']:
                leaders[row['tgid']][row['comm']] += (row['win_to'] - row['win_from'] + 1) \
                    if isinstance(row['win_to'], int) and isinstance(row['win_from'], int) else 1
        self.proc_labels = {}
        for tgid, names in self.guest_names.items():
            lead = leaders.get(tgid)
            name = lead.most_common(1)[0][0] if lead else max(names.items(), key=lambda kv: kv[1])[0]
            self.proc_labels[('g', tgid)] = f'{name} [{tgid}]' if tgid else 'guest unattributed (tgid 0)'

    def proc_label(self, pk):
        if pk[0] == 'g':
            return self.proc_labels.get(pk, f'guest [{pk[1]}]')
        return f'{pk[1]}:{pk[2]}'

    # -- derived queries -------------------------------------------------------------------------------------
    def kind_id(self, layer, name):
        return self.kind_ids.get((LAYER_NAMES.index(layer), name))

    def per_window(self, layer, kind_name, what='cnt'):
        """{win: value} of a count or summed duration for one named kind."""
        li = LAYER_NAMES.index(layer)
        k = self.kind_ids.get((li, kind_name))
        if k is None:
            return None
        src = self.cnt if what == 'cnt' else self.dsum
        return {w['win']: src.get((w['win'], li, k), 0) for w in self.windows}

    def proc_cpu(self, windows):
        """{proc_key: cpu_ns} over the given windows (core and gpud/comp rows each need a usable layer window)."""
        tot = defaultdict(int)
        for w in windows:
            row = self.cpu.get(w['win'])
            if not row:
                continue
            for pk, v in row.items():
                layer = 'core' if pk[0] == 'g' else pk[1]
                if self.usable(w['win'], layer):
                    tot[pk] += v
        return tot

    def frame_gap_runs(self, windows, min_windows=2):
        """Runs of core windows with zero DRM_ATOMIC records:
        [(core_from, core_to, n_windows, n_complete, outer_from, outer_to)].

        core = first zero window start .. last zero window end (the stall certainly covers the sampled time in
        it); outer = end of the last non-zero window before .. start of the first non-zero window after (the
        stall edges lie somewhere in these margins).  A zero in a partial window is unknown but consistent with
        a stall, so it does not end a run; any non-zero count ends it.  A hole of missing windows
        (> 1.6 cadence start to start) also ends it."""
        k = self.kind_ids.get((0, 'DRM_ATOMIC'))
        if k is None:
            return []
        runs, cur = [], []
        before = None          # last non-zero window before the current run
        prev = None
        cad = self.cadence_ns
        core = [w for w in windows if 'core' in w['layers']]
        for w in core:
            n = self.cnt.get((w['win'], 0, k), 0)
            if prev is not None and w['t0'] - prev['t0'] > 1.6 * cad and cur:
                runs.append((cur, before, None))
                cur, before = [], None
            if n == 0:
                cur.append(w)
            else:
                if cur:
                    runs.append((cur, before, w))
                    cur = []
                before = w
            prev = w
        if cur:
            runs.append((cur, before, None))
        out = []
        for ws, bef, aft in runs:
            ncomp = sum(1 for w in ws if w['layers']['core']['state'] == STATE_COMPLETE)
            if len(ws) >= min_windows and ncomp:
                lo, hi = ws[0]['t0'], ws[-1]['t1']
                out.append((lo, hi, len(ws), ncomp, bef['t1'] if bef and lo - bef['t1'] <= cad else lo,
                            aft['t0'] if aft else hi))
        return out


# ------------------------------------------------------------------------------------------------------------------
# series

RULE_BY_TEXT = {r.text: r for r in FAM.RULES.values()}


class SeriesSet:
    def __init__(self, store):
        self.store = store
        self.table = store.series_table()
        self.by_id = {r['series_id']: r for r in self.table}
        self.index = defaultdict(list)       # (family, field) -> [row]
        for r in self.table:
            self.index[(r['family'], r['field'])].append(r)
        self.data = {}

    def find(self, family, field, key=None):
        """Series ids of (family, field); `key` is None (any), a str (exact) or a callable on the key."""
        out = []
        for r in self.index.get((family, field), ()):
            if key is None or (key(r['key']) if callable(key) else r['key'] == key):
                out.append(r['series_id'])
        return out

    def find_all(self, family, fields, key=None):
        out = []
        for f in fields:
            out += self.find(family, f, key)
        return out

    def keys(self, family, field):
        return sorted({r['key'] for r in self.index.get((family, field), ())})

    def rule(self, sid):
        """(period_ns, jitter) of the series' emission rule when it is periodic, else None."""
        rule = RULE_BY_TEXT.get(self.by_id[sid]['emission_rule'])
        if rule is None or rule.period_s <= 0:
            return None
        return int(rule.period_s * NS), rule.jitter

    def load(self, sids):
        want = set(sids) - set(self.data)
        if not want:
            return
        acc = defaultdict(lambda: ([], []))
        for ids, t, v, src in self.store.points():
            for sid, tt, vv in zip(ids, t, v):
                if sid in want:
                    p = acc[sid]
                    p[0].append(tt)
                    p[1].append(vv)
        for sid in want:
            ts, vs = acc.get(sid, ([], []))
            if ts and any(b < a for a, b in zip(ts, ts[1:])):
                order = sorted(range(len(ts)), key=ts.__getitem__)
                ts = [ts[i] for i in order]
                vs = [vs[i] for i in order]
            self.data[sid] = (ts, vs)

    def points(self, sid):
        return self.data.get(sid, ([], []))


def clip_pieces(pieces, t0, t1):
    """Pieces (ta, tb, v) overlapping [t0, t1)."""
    starts = [p[0] for p in pieces]
    lo = bisect.bisect_left(starts, t0)
    while lo > 0 and pieces[lo - 1][1] > t0:
        lo -= 1
    hi = bisect.bisect_left(starts, t1)
    return pieces[lo:hi]
