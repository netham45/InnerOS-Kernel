"""Perfetto trace export: track layout and the segment cutter.

    run(spec, root, outdir, session=None) -> [trace-001.pftrace, ...]

Reads one session store (spec['sessions'][0] unless `session=(run, session_id)`), streams its records
window by window and writes one or more self-contained `.pftrace` files (plus `trace-meta.json` with the
per-file numbers).  Each file carries its own interned names, track descriptors, metadata, coverage, series
and events, so any file opens alone in ui.perfetto.dev.

Timestamps are guest monotonic ns minus an origin (interval start - 1 s; in every file's metadata), so all
segments of one export share one time axis.

Track layout (top-level groups, in this order):
  pfview                      metadata instant, per-layer coverage (one slice per sampling window named by its
                              state; a window the layer has no record for is named "absent (no window record)"),
                              capability slices (a gated layer that was not recorded says "not recorded", never zero)
  core host threads, gpud,    host threads by role (comm = role name): one thread track per BSD tid, one child
  compositor                  track per kind
  unattributed                records whose kind has no thread (ident 3): one track per (layer, kind)
  unresolved                  records whose tid is in no identity table (ident 4): one track per (layer, tid)
  <comm> [tgid]               guest processes (process descriptor, pid = tgid, name = leader comm intervals), ordered
                              by record count.  The top-N by records (tracks.expand_top_processes) are expanded: a
                              thread track per tid with one child track per kind; all others get one aggregated
                              track "all threads" (slice args carry the tid).  Slices of one track that overlap go
                              to extra lanes ("<name> #2", ...).
  events                      one instant track per events.tsv class
  series                      one group per series family, one counter track per series
  "THR_CPU % of one CPU"      counter under every process / host thread: the sum over its thread samples of
                              cpu delta / sample interval.  THR_CPU records are counters only, never slices.
Zero-duration records are instants.

Flows (matched inside one sampling window, ordered by time):
  guest fence   DRM_VQ_QUEUED.b -> GPU_JOB_HEADER.c -> DRM_FENCE_{SIGNAL,WAIT_BEGIN,WAKE,WAIT_END}.a
  vtest         core GPU_JOB_VTEST.b / GPU_VTEST_SEND.a -> gpud GPUD_VTEST_READ.a with the serial shifted by -1
                (core serial = gpud serial + 1); first core event, last send, then the read
Match rates are in each file's metadata (`flow_stats.segment.*`) and in trace-meta.json.

Cutting: windows are added to the current file until the next window would exceed the slice budget (slices +
instants; counters, coverage, events and series do not count), then a new file starts at that window boundary.
A single window above the budget gets its own file.  Memory: the `win` column of one storage segment, one window of
columns and output, the series points of the session (typed arrays) and the track descriptors.
"""

import json
import os
import resource
import struct
import sys
import time
import zlib
from array import array
from bisect import bisect_left
from collections import Counter, defaultdict
from heapq import merge
from itertools import groupby

from . import native, pftrace as pb, viewspec
from .pftrace import varint
from .overview import drop_share
from .records import kind_mode_names
from .store import REC_COLUMNS, REC_EXT, REC_TYPES, Store

U64 = (1 << 64) - 1
NS_S = 1_000_000_000
LAYERS = ('core', 'gpud', 'comp')
HOST_GROUP_NAMES = ('core host threads', 'gpud', 'compositor')
HOST_PID_BASE = 2_000_000_000
HOST_TID_BASE = 0x40000000
MAX_NAME = 120
COVERAGE_FIELDS = ('declared', 'received', 'dropped', 'orphans', 'sampled', 'thinned', 'stretched',
                   'sampler_overruns')

# wire pieces of the hot path, tags computed from the field numbers in pftrace.py
SEQ = pb.tag(pb.PACKET_SEQ_ID, 0) + b'\x01' + pb.tag(pb.PACKET_SEQ_FLAGS, 0) + b'\x02'
TS = pb.tag(pb.PACKET_TIMESTAMP, 0)
TE = pb.tag(pb.PACKET_TRACK_EVENT, 2)
T_BEGIN = pb.tag(pb.TE_TYPE, 0) + bytes((pb.SLICE_BEGIN,))
T_END = pb.tag(pb.TE_TYPE, 0) + bytes((pb.SLICE_END,))
T_INSTANT = pb.tag(pb.TE_TYPE, 0) + bytes((pb.INSTANT,))
T_COUNTER = pb.tag(pb.TE_TYPE, 0) + bytes((pb.COUNTER,))
UUID = pb.tag(pb.TE_TRACK_UUID, 0)
NAME_IID = pb.tag(pb.TE_NAME_IID, 0)
NAME_STR = pb.tag(pb.TE_NAME, 2)
ANN = pb.tag(pb.TE_DEBUG_ANNOTATIONS, 2)
FLOW = pb.tag(pb.TE_FLOW_IDS, 1)
TERM = pb.tag(pb.TE_TERMINATING_FLOW_IDS, 1)
DBL = pb.tag(pb.TE_DOUBLE_COUNTER_VALUE, 1)
DA_IID = pb.tag(pb.DA_NAME_IID, 0)
DA_UINT = pb.tag(pb.DA_UINT, 0)
FRAME = b'\x0a'
pack_q = struct.Struct('<Q').pack
pack_d = struct.Struct('<d').pack

# annotation-name iids (interned in every file)
A_A, A_B, A_C, A_IDENT, A_TID = 1, 2, 3, 4, 5
ANN_NAMES = {A_A: 'a', A_B: 'b', A_C: 'c', A_IDENT: 'ident', A_TID: 'tid'}
IDENT_ANN = lambda idn: ANN + b'\x04' + DA_IID + b'\x04' + DA_UINT + bytes((idn,))

# per-kind flag and flow roles
K_PLAIN, K_SKIP, K_THR, K_FLOW = 0, 1, 2, 3
R_VQ, R_HEADER, R_FENCE, R_JOBV, R_SEND, R_READ = 1, 2, 3, 4, 5, 6
FENCE_KINDS = ('DRM_FENCE_SIGNAL', 'DRM_FENCE_WAIT_BEGIN', 'DRM_FENCE_WAKE', 'DRM_FENCE_WAIT_END')


def ev_packet(ts, te):
    body = TS + varint(ts) + SEQ + TE + varint(len(te)) + te
    return FRAME + varint(len(body)) + body


def abc(a, b, c, extra=b''):
    va, vb, vc = varint(a), varint(b), varint(c)
    return (ANN + bytes((3 + len(va),)) + DA_IID + b'\x01' + DA_UINT + va
            + ANN + bytes((3 + len(vb),)) + DA_IID + b'\x02' + DA_UINT + vb
            + ANN + bytes((3 + len(vc),)) + DA_IID + b'\x03' + DA_UINT + vc + extra)


def ann_str(name, text):
    return pb.f_bytes(pb.TE_DEBUG_ANNOTATIONS, pb.debug_annotation(name=name, string=text))


def ann_int(name, v):
    return pb.f_bytes(pb.TE_DEBUG_ANNOTATIONS, pb.debug_annotation(name=name, int_=v))


def ann_dbl(name, v):
    return pb.f_bytes(pb.TE_DEBUG_ANNOTATIONS, pb.debug_annotation(name=name, double=v))


def name_field(name):
    raw = name.encode('utf-8', 'replace')
    return NAME_STR + varint(len(raw)) + raw


def flat(prefix, value, out):
    """Flatten nested json-like values into (dotted name, scalar) pairs."""
    if isinstance(value, dict):
        for k in sorted(value, key=str):
            flat(f'{prefix}.{k}' if prefix else str(k), value[k], out)
    elif isinstance(value, (list, tuple)):
        out.append((prefix, json.dumps(value)))
    else:
        out.append((prefix, value))


def peak_rss_mb():
    """Peak resident set of this process (VmHWM: RUSAGE_SELF would carry the parent's peak across fork+exec)."""
    with open('/proc/self/status') as f:
        for line in f:
            if line.startswith('VmHWM:'):
                return int(line.split()[1]) / 1024.0
    return resource.getrusage(resource.RUSAGE_SELF).ru_maxrss / 1024.0


class ColumnStream:
    """Sequential reader of one zlib-compressed little-endian column file (store.dump_array format)."""
    CHUNK = 1 << 16

    def __init__(self, path, typecode):
        self.f = open(path, 'rb')
        self.dec = zlib.decompressobj()
        self.buf = bytearray()
        self.code = typecode
        self.size = array(typecode).itemsize
        self.eof = False

    def take(self, n):
        need = n * self.size
        buf, dec = self.buf, self.dec
        while len(buf) < need:
            room = max(need - len(buf), self.CHUNK)          # never expand more than the rows asked for (+ a chunk)
            if dec.unconsumed_tail:
                buf += dec.decompress(dec.unconsumed_tail, room)
                continue
            if self.eof:
                break
            data = self.f.read(self.CHUNK)
            if data:
                buf += dec.decompress(data, room)
            else:
                buf += dec.flush()
                self.eof = True
        if len(buf) < need:
            raise ValueError(f'{self.f.name}: column ends {need - len(buf)} bytes short')
        out = array(self.code)
        out.frombytes(bytes(self.buf[:need]))
        del self.buf[:need]
        if sys.byteorder == 'big':
            out.byteswap()
        return out

    def close(self):
        self.f.close()


# ------------------------------------------------------------------- tracks

class Tracks:
    """uuid -> (parent_uuid, encoded TrackDescriptor)."""

    def __init__(self):
        self.next_uuid = 1
        self.desc = {}

    def new(self, parent, **kw):
        uuid = self.next_uuid
        self.next_uuid += 1
        self.desc[uuid] = (parent, pb.track_descriptor(uuid, parent_uuid=parent, **kw))
        return uuid


class Slot:
    """A logical track: slices that overlap go to the next lane's track."""
    __slots__ = ('tracks', 'parent', 'name', 'ends', 'pre', 'uuids', 'agg')

    def __init__(self, tracks, parent, name, agg=False):
        self.tracks, self.parent, self.name, self.agg = tracks, parent, name, agg
        self.ends, self.pre, self.uuids = [], [], []
        self.add_lane()

    def add_lane(self):
        i = len(self.uuids)
        u = self.tracks.new(self.parent, name=self.name if i == 0 else f'{self.name} #{i + 1}')
        self.uuids.append(u)
        self.pre.append(UUID + varint(u))
        self.ends.append(0)


class Identity:
    """Process and thread names from identity.tsv (comm intervals)."""

    def __init__(self, rows):
        self.leader = defaultdict(list)     # tgid -> [(win_from, comm)] of the thread with gtid == tgid
        self.other = defaultdict(Counter)   # tgid -> comm -> windows (non-leader threads)
        self.gth = defaultdict(list)        # (tgid, gtid) -> [(win_from, comm)]
        self.bth = defaultdict(list)        # (tgid, btid) -> ...
        self.host = defaultdict(list)       # btid (tgid 0) -> ...
        for r in rows:
            tg, g, b, cm, wf = r['tgid'], r['gtid'], r['btid'], r['comm'], r['win_from']
            if tg:
                if g == tg:
                    self.leader[tg].append((wf, cm))
                else:
                    wt = r['win_to'] if isinstance(r['win_to'], int) else wf
                    self.other[tg][cm] += wt - wf + 1
                if g:
                    self.gth[(tg, g)].append((wf, cm))
                if b:
                    self.bth[(tg, b)].append((wf, cm))
            elif b:
                self.host[b].append((wf, cm))

    @staticmethod
    def join(entries, limit=4):
        seen = []
        for _, cm in sorted(entries):
            if cm and cm not in seen:
                seen.append(cm)
        if len(seen) > limit:
            seen = seen[:limit - 1] + ['...']
        return ' > '.join(seen)

    def process(self, tg):
        name = self.join(self.leader.get(tg, ()))
        if not name:
            other = self.other.get(tg)
            name = other.most_common(1)[0][0] if other else ''
        return name or '?'

    def guest_thread(self, tg, tid, space):
        return self.join((self.gth if space == 0 else self.bth).get((tg, tid), ()))

    def host_thread(self, btid):
        return self.join(self.host.get(btid, ()))


class Layout:
    """Creates group / thread / counter tracks on first use."""

    def __init__(self, tracks, ident, rank_of):
        self.t = tracks
        self.ident = ident
        self.rank_of = rank_of
        self.cache = {}
        self.pids = {}
        self.next_pid = HOST_PID_BASE

    def root(self, key, name, rank):
        u = self.cache.get(key)
        if u is None:
            u = self.cache[key] = self.t.new(None, name=name, sibling_order_rank=rank,
                                             child_ordering=pb.ORDER_LEXICOGRAPHIC)
        return u

    def child(self, key, parent, name, **kw):
        u = self.cache.get(key)
        if u is None:
            u = self.cache[key] = self.t.new(parent, name=name, **kw)
        return u

    def pfview(self):
        return self.root('pfview', 'pfview (metadata, coverage, capability)', 0)

    def proc(self, tg):
        u = self.cache.get(('p', tg))
        if u is None:
            name = self.ident.process(tg)
            u = self.cache[('p', tg)] = self.t.new(
                None, process=pb.process_descriptor(tg, name), name=f'{name} [{tg}]',
                sibling_order_rank=100 + self.rank_of.get(tg, 100000), child_ordering=pb.ORDER_LEXICOGRAPHIC)
            self.pids[u] = tg
        return u

    def guest_thread(self, tg, tid, space, row_comm):
        key = ('gt', tg, tid, space)
        u = self.cache.get(key)
        if u is None:
            name = self.ident.guest_thread(tg, tid, space) or row_comm or '?'
            label = f'{name} [{tid}]' if space == 0 else f'{name} [bsd {tid}]'
            # guest and BSD tids share one axis in Perfetto: BSD tids move to the host range, no collisions
            ptid = tid if space == 0 else HOST_TID_BASE + tid
            u = self.cache[key] = self.t.new(self.proc(tg), thread=pb.thread_descriptor(tg, ptid, label), name=label,
                                             child_ordering=pb.ORDER_LEXICOGRAPHIC)
        return u

    def _synthetic_process(self, key, name, rank):
        u = self.cache.get(key)
        if u is None:
            pid = self.next_pid
            self.next_pid += 1
            u = self.cache[key] = self.t.new(None, process=pb.process_descriptor(pid, name), name=name,
                                             sibling_order_rank=rank, child_ordering=pb.ORDER_LEXICOGRAPHIC)
            self.pids[u] = pid
        return u

    def host_thread(self, L, tid, space, row_comm):
        """Thread track for a record without a guest process: BSD host thread (space 1) or guest tid (space 0)."""
        key = ('ht', L, tid, space)
        u = self.cache.get(key)
        if u is None:
            if space == 0:
                parent = self._synthetic_process('g0', 'guest threads without a process (tgid 0)', 90)
                name = f'{row_comm or "?"} [{tid}]'
                ptid = tid
            else:
                parent = self._synthetic_process(('h', L), HOST_GROUP_NAMES[L], 1 + L)
                name = f'{row_comm or self.ident.host_thread(tid) or "?"} [bsd {tid}]'
                ptid = HOST_TID_BASE + tid
            u = self.cache[key] = self.t.new(parent, thread=pb.thread_descriptor(self.pids[parent], ptid, name),
                                             name=name, child_ordering=pb.ORDER_LEXICOGRAPHIC)
        return u

    def unresolved_thread(self, L, tid):
        grp = self.root('unres', 'unresolved (tid in no identity table)', 91)
        return self.child(('ur', L, tid), grp, f'{LAYERS[L]} tid {tid}', child_ordering=pb.ORDER_LEXICOGRAPHIC)

    def unattributed(self, L):
        grp = self.root('unattr', 'unattributed (kind has no thread)', 92)
        return self.child(('ua', L), grp, LAYERS[L], child_ordering=pb.ORDER_LEXICOGRAPHIC)

    def cpu_counter(self, pk, row_comm):
        u = self.cache.get(('cpu', pk))
        if u is None:
            if isinstance(pk, int):
                parent = self.proc(pk)
            else:
                L, tid, unres = pk
                parent = self.unresolved_thread(L, tid) if unres else self.host_thread(L, tid, 1, row_comm)
            u = self.cache[('cpu', pk)] = self.t.new(parent, name='THR_CPU % of one CPU',
                                                     counter=pb.counter_descriptor('%'))
        return u


# ------------------------------------------------------------------ output

class SegFile:
    """One self-contained .pftrace."""

    def __init__(self, path, index, tracks, interned):
        self.path, self.index, self.tracks = path, index, tracks
        self.w = pb.TraceWriter(path)
        self.declared = set()
        self.slices = 0
        self.win_lo = self.win_hi = None
        self.nwin = 0
        self.series_points = self.events = 0
        self.t_lo = self.t_hi = None
        self.w.write(pb.packet(interned=interned, flags=pb.SEQ_INCREMENTAL_STATE_CLEARED))

    def declare(self, used):
        out = []
        declared, desc = self.declared, self.tracks.desc
        for u in sorted(used):
            chain = []
            while u is not None and u not in declared:
                declared.add(u)
                chain.append(u)
                u = desc[u][0]
            for x in reversed(chain):
                out.append(pb.packet(track_descriptor_=desc[x][1]))
        if out:
            self.w.write(b''.join(out), len(out))

    def write(self, used, parts):
        self.declare(used)
        if parts:
            self.w.write(b''.join(parts), len(parts))

    def add_window(self, used, parts, slices, wid):
        self.write(used, parts)
        self.slices += slices
        if self.win_lo is None:
            self.win_lo = wid
        self.win_hi = wid
        self.nwin += 1


# ----------------------------------------------------------------- exporter

class Exporter:
    BLOCK = 1 << 16                 # rows read from the storage columns at a time

    def __init__(self, spec, root, outdir, run, sid):
        self.spec, self.outdir, self.run_name, self.sid = spec, outdir, run, sid
        self.path = viewspec.store_dir(root, run, sid)
        self.store = Store(self.path)
        self.meta = self.store.meta
        self.kinds = self.store.kinds()
        self.strings = self.store.strings()
        self.budget = spec['budget']['max_slices']
        self.T0, self.T1 = viewspec.resolve_interval(spec, self.path)
        self.whole = viewspec.is_whole_session(spec, self.path)
        self.origin = self.T0 - NS_S
        self.win_range = None
        if self.whole:
            self.R0, self.R1 = -(1 << 62), 1 << 62       # records: no trimming
            self.E0, self.E1 = self.origin, self.T1 + NS_S
            ev_ts = [e['t_guest_ns'] for e in self.store.events() if isinstance(e['t_guest_ns'], int)]
            if ev_ts:                                    # launch / session-end / pre-window events stay inside
                self.E0, self.E1 = min(self.E0, min(ev_ts)), max(self.E1, max(ev_ts) + 1)
                self.origin = self.E0
        else:
            self.win_range = viewspec.window_range(self.path, self.T0, self.T1)
            if self.win_range is None:
                raise viewspec.SpecError('no sampling window overlaps the interval')
            self.R0, self.R1 = self.T0, self.T1
            self.E0, self.E1 = self.T0, self.T1
        self.win_by_id = defaultdict(dict)
        windows = self.store.windows()
        for r in windows:
            self.win_by_id[r['win']][r['layer']] = r
        self.layers_seen = {r['layer'] for r in windows}
        self.tracks = Tracks()
        self.slots = {}
        self.flow_id = 0
        self.stats = {'fence': Counter(), 'vtest': Counter()}
        self.seg_stats = self.wstats = None
        self.filtered = Counter()
        self.max_lane = 1
        self.rows_in = self.rows_out = 0
        self.prev_unmatched_core = set()
        self.last_t0 = self.E0
        self.parts, self.used, self.wcount = [], set(), 0
        self._build_kinds()

    # -- kinds ----------------------------------------------------------------
    def _build_kinds(self):
        """kd[layer][kind] = (flag, name field bytes, tid space (0 guest, 1 bsd), flow role, name)."""
        self.kd = [[None] * 65536 for _ in LAYERS]
        self.names = {}
        for L, layer in enumerate(LAYERS):
            for ks, v in self.kinds[layer].items():
                k = int(ks)
                if k >= 65535:
                    continue
                name = v['name']
                allowed = viewspec.kind_allowed(self.spec, name)
                mode = kind_mode_names(layer, name, v.get('doc', ''))
                space = 0 if mode in (native.MODE_GUEST_TID, native.MODE_GUEST_TGID, native.MODE_EITHER) else 1
                flag, role = K_PLAIN, 0
                if not allowed:
                    flag = K_SKIP
                elif name == 'THR_CPU':
                    flag = K_THR
                elif name == 'DRM_VQ_QUEUED':
                    flag, role = K_FLOW, R_VQ
                elif name == 'GPU_JOB_HEADER':
                    flag, role = K_FLOW, R_HEADER
                elif name in FENCE_KINDS:
                    flag, role = K_FLOW, R_FENCE
                elif L == 0 and name == 'GPU_JOB_VTEST':
                    flag, role = K_FLOW, R_JOBV
                elif L == 0 and name == 'GPU_VTEST_SEND':
                    flag, role = K_FLOW, R_SEND
                elif L == 1 and name == 'GPUD_VTEST_READ':
                    flag, role = K_FLOW, R_READ
                self.names[k + 1] = name
                self.kd[L][k] = (flag, NAME_IID + varint(k + 1), space, role, name)

    def kind_info(self, L, k):
        """A kind missing from kinds.json: named by its number, with the name written inline."""
        name = f'kind {k}'
        info = (K_PLAIN if viewspec.kind_allowed(self.spec, name) else K_SKIP, name_field(name), 1, 0, name)
        self.kd[L][k] = info
        return info

    # -- pre-pass ----------------------------------------------------------
    def prepass(self):
        """Records per tgid over allowed non-THR_CPU kinds -> expanded set and process order."""
        counts = Counter()
        lo, hi = self.win_range or (None, None)
        for _, cols in self.store.iter_segments(['layer', 'kind', 'tgid'], lo, hi):
            for (tg, L, k), n in Counter(zip(cols['tgid'], cols['layer'], cols['kind'])).items():
                if tg:
                    info = self.kd[L][k] or self.kind_info(L, k)
                    if info[0] in (K_PLAIN, K_FLOW):
                        counts[tg] += n
        order = [tg for tg, _ in counts.most_common()]
        self.expanded = set(order[:self.spec['tracks']['expand_top_processes']])
        self.proc_records = counts
        self.layout = Layout(self.tracks, Identity(self.store.identity()), {tg: i for i, tg in enumerate(order)})

    # -- series and events ---------------------------------------------------
    def load_series(self):
        ids, ts, vs = array('i'), array('q'), array('d')
        for i, t, v, _ in self.store.points():
            ids.extend(i)
            ts.extend(t)
            vs.extend(v)
        n = len(ts)
        cuts = [i + 1 for i, (a, b) in enumerate(zip(ts, ts[1:])) if a > b]     # points are time-ordered but for a few
        self.sp_out_of_order = len(cuts)
        if cuts:                                                                # merge the ascending runs (stable)
            bounds = [0] + cuts + [n]
            runs = [zip(ts[a:b], ids[a:b], vs[a:b]) for a, b in zip(bounds, bounds[1:])]
            ids, ts, vs = array('i'), array('q'), array('d')
            for t, i, v in merge(*runs):
                ts.append(t)
                ids.append(i)
                vs.append(v)
        self.sp_id, self.sp_t, self.sp_v = ids, ts, vs
        self.sp_lo, self.sp_hi = bisect_left(ts, self.E0), bisect_left(ts, self.E1)
        self.sp_outside = n - (self.sp_hi - self.sp_lo)
        self.series = {r['series_id']: r for r in self.store.series_table()}
        events = list(self.store.events())
        self.events_all = len(events)
        self.events = sorted((e for e in events if self.E0 <= e['t_guest_ns'] < self.E1),
                             key=lambda e: e['t_guest_ns'])
        self.ev_t = [e['t_guest_ns'] for e in self.events]

    def series_track(self, sid):
        lay = self.layout
        u = lay.cache.get(('s', sid))
        if u is None:
            r = self.series.get(sid)
            if r is None:
                fam, name, unit, desc = 'unknown family', f'series {sid}', '', ''
            else:
                fam, unit = r['family'] or 'series', r['unit']
                name = (f'{r["key"]} ' if r['key'] else '') + r['field'] + (f' [{unit}]' if unit else '')
                desc = f'kind={r["kind"]}; unit={unit or "-"}; {r["emission_rule"]}'
            grp = lay.child(('sf', fam), lay.root('series', 'series (counters by family)', 200), fam,
                            child_ordering=pb.ORDER_LEXICOGRAPHIC)
            u = lay.cache[('s', sid)] = self.tracks.new(grp, name=name, counter=pb.counter_descriptor(unit),
                                                        description=desc)
        return u

    # -- rows -----------------------------------------------------------------
    def make_slot(self, key, L, tid, tg, cm, ki):
        lay = self.layout
        comm = self.strings[cm] if cm < len(self.strings) else ''
        if isinstance(key, int):
            slot = Slot(self.tracks, lay.proc(tg), 'all threads', agg=True)
        elif key[0] == 0:
            slot = Slot(self.tracks, lay.guest_thread(tg, tid, ki[2], comm), ki[4])
        elif key[0] == 1:
            slot = Slot(self.tracks, lay.host_thread(L, tid, ki[2], comm), ki[4])
        elif key[0] == 2:
            slot = Slot(self.tracks, lay.unattributed(L), ki[4])
        else:
            slot = Slot(self.tracks, lay.unresolved_thread(L, tid), 'records', agg=True)
        self.slots[key] = slot
        return slot

    def emit_row(self, L, k, tid, t, d, a, b, c, tg, cm, idn, ki, flow=b''):
        tt = t - self.origin
        if tt < 0:
            d = max(0, d + tt)
            tt = 0
        if tg:
            key = (0, tg, tid, k) if tg in self.expanded else tg
        elif idn == 3:
            key = (2, L, k)
        elif idn == 4:
            key = (3, L, tid)
        else:
            key = (1, L, tid, k)
        slot = self.slots.get(key)
        if slot is None:
            slot = self.make_slot(key, L, tid, tg, cm, ki)
        extra = IDENT_ANN(idn) if idn else b''
        if slot.agg and idn != 3:
            vt = varint(tid)
            extra += ANN + bytes((3 + len(vt),)) + DA_IID + b'\x05' + DA_UINT + vt
        ann = abc(a, b, c, extra)
        if d:
            ends = slot.ends
            lane = 0
            for e in ends:
                if e <= tt:
                    break
                lane += 1
            else:
                slot.add_lane()
                if lane >= self.max_lane:
                    self.max_lane = lane + 1
            ends[lane] = tt + d
            pre = slot.pre[lane]
            self.used.add(slot.uuids[lane])
            te_b = T_BEGIN + pre + ki[1] + ann + flow
            te_e = T_END + pre
            body_b = TS + varint(tt) + SEQ + TE + varint(len(te_b)) + te_b
            body_e = TS + varint(tt + d) + SEQ + TE + varint(len(te_e)) + te_e
            self.parts.append(FRAME + varint(len(body_b)) + body_b + FRAME + varint(len(body_e)) + body_e)
        else:
            self.used.add(slot.uuids[0])
            te_b = T_INSTANT + slot.pre[0] + ki[1] + ann + flow
            body_b = TS + varint(tt) + SEQ + TE + varint(len(te_b)) + te_b
            self.parts.append(FRAME + varint(len(body_b)) + body_b)
        self.wcount += 1

    def named_slice(self, slot, tt, d, name, annotations=()):
        """Slice (d > 0) or instant on a slot with a plain-string name (coverage, capability)."""
        nm, anns = name_field(name), b''.join(annotations)
        if tt < 0:
            d += tt
            tt = 0
        if d > 0:
            lane = 0
            for e in slot.ends:
                if e <= tt:
                    break
                lane += 1
            else:
                slot.add_lane()
            slot.ends[lane] = tt + d
            self.used.add(slot.uuids[lane])
            self.parts.append(ev_packet(tt, T_BEGIN + slot.pre[lane] + nm + anns))
            self.parts.append(ev_packet(tt + d, T_END + slot.pre[lane]))
        else:
            self.used.add(slot.uuids[0])
            self.parts.append(ev_packet(tt, T_INSTANT + slot.pre[0] + nm + anns))

    # -- one window --------------------------------------------------------------
    def process_window(self, wid, cw):
        """Encode one window into self.parts / self.used; returns its slice count."""
        self.parts, self.used, self.wcount = [], set(), 0
        self.wstats = {'fence': Counter(), 'vtest': Counter()}
        kd, T0, T1, emit = self.kd, self.R0, self.R1, self.emit_row
        cpu = defaultdict(int)
        cpu_comm = {}
        frows = []
        filtered = self.filtered
        n = 0
        for L, k, t, d, tid, a, b, c, tg, cm, idn in zip(cw['layer'], cw['kind'], cw['t'], cw['dur'], cw['tid'],
                                                         cw['a'], cw['b'], cw['c'], cw['tgid'], cw['comm'],
                                                         cw['ident']):
            n += 1
            if t >= T1 or t + d < T0:
                continue
            ki = kd[L][k] or self.kind_info(L, k)
            flag = ki[0]
            if flag == K_PLAIN:
                emit(L, k, tid, t, d, a, b, c, tg, cm, idn, ki)
            elif flag == K_THR:
                if b != U64 and d > 0 and idn != 3:
                    pk = tg if tg else (L, tid, idn == 4)
                    cpu[(pk, t, d)] += b
                    if pk not in cpu_comm:
                        cpu_comm[pk] = '' if tg else self.strings[cm]
            elif flag == K_FLOW:
                frows.append((ki[3], L, k, tid, t, d, a, b, c, tg, cm, idn, ki))
            else:
                filtered[ki[4]] += 1
        self.rows_in += n
        if frows:
            self.flows(frows)
        if cpu:
            lay, origin = self.layout, self.origin
            for (pk, t, d), s in cpu.items():
                u = lay.cpu_counter(pk, cpu_comm[pk])
                self.used.add(u)
                self.parts.append(ev_packet(max(0, t - origin), T_COUNTER + UUID + varint(u) + DBL + pack_d(s * 100.0 / d)))
                # terminating sample: a counter is a step function, so without it the value would hold until the next window
                self.parts.append(ev_packet(max(0, t + d - origin), T_COUNTER + UUID + varint(u) + DBL + pack_d(0.0)))
        self.coverage(wid)
        self.rows_out += self.wcount
        return self.wcount

    def cov_slot(self, L):
        s = self.slots.get(('cov', L))
        if s is None:
            s = self.slots[('cov', L)] = Slot(self.tracks, self.layout.pfview(), f'coverage {LAYERS[L]}')
        return s

    def window_t0(self, wid):
        rows = self.win_by_id.get(wid)
        if rows:
            self.last_t0 = min(r['t0_guest_ns'] for r in rows.values())
        return self.last_t0

    def coverage(self, wid):
        rows = self.win_by_id.get(wid)
        if not rows:
            return
        t0 = min(r['t0_guest_ns'] for r in rows.values())
        t1 = max(r['t1_guest_ns'] for r in rows.values())
        for L, layer in enumerate(LAYERS):
            r = rows.get(layer)
            if r is None:
                if layer in self.layers_seen:
                    self.named_slice(self.cov_slot(L), t0 - self.origin, t1 - t0, 'absent (no window record)',
                                     [ann_int('win', wid)])
                continue
            anns = [ann_int('win', wid)] + [ann_int(f, r[f]) for f in COVERAGE_FIELDS]
            share = drop_share(r['dropped'], max(r['declared'], 0))
            if share is not None:
                anns.append(ann_dbl('drop_share', share))
            self.named_slice(self.cov_slot(L), r['t0_guest_ns'] - self.origin,
                             r['t1_guest_ns'] - r['t0_guest_ns'], r['state'], anns)

    # -- flows ------------------------------------------------------------------
    def flows(self, frows):
        """Chain the fence and vtest rows of one window; emit every flow row (chained or not)."""
        fs, vs = self.wstats['fence'], self.wstats['vtest']
        fence, vcore, vread = defaultdict(list), defaultdict(list), defaultdict(list)
        for i, row in enumerate(frows):
            role = row[0]
            key = row[7] if role in (R_VQ, R_JOBV) else row[8] if role == R_HEADER else row[6]
            if role <= R_FENCE:
                if key:
                    fence[key].append(i)
            elif role == R_READ:
                vread[key].append(i)
            elif key:
                vcore[key].append(i)
        flow_of = {}

        def chain(idxs):
            fb = pack_q(self.flow_id + 1)
            self.flow_id += 1
            last = len(idxs) - 1
            for n, i in enumerate(idxs):
                flow_of[i] = (TERM if n == last else FLOW) + fb

        for key, idxs in fence.items():
            roles = {frows[i][0] for i in idxs}
            for i in idxs:
                r = frows[i][0]
                if r == R_VQ:
                    fs['vq'] += 1
                    fs['vq_with_header'] += R_HEADER in roles
                    fs['vq_with_fence_event'] += R_FENCE in roles
                elif r == R_HEADER:
                    fs['header'] += 1
                    fs['header_with_vq'] += R_VQ in roles
                else:
                    fs['fence_event'] += 1
                    fs['fence_event_with_vq_or_header'] += bool(roles & {R_VQ, R_HEADER})
            if len(idxs) > 1:
                chain(sorted(idxs, key=lambda i: (frows[i][4], frows[i][0], i)))
                fs['chains'] += 1
        # core request serial = gpud serial + 1; the ordinal (low 32 bits) is equal
        shifted = defaultdict(list)
        for key, idxs in vcore.items():
            shifted[key - (1 << 32) if key >> 32 else key].extend(idxs)
        unmatched = set()
        for sk in shifted:
            vs['core_requests'] += 1
            if sk in vread:
                vs['core_requests_matched'] += 1
            else:
                unmatched.add(sk)
        for key, ridx in vread.items():
            vs['reads'] += len(ridx)
            if key in vcore:
                vs['reads_matched_if_unshifted'] += len(ridx)
            if key in shifted:
                vs['reads_matched'] += len(ridx)
                core = sorted(shifted[key], key=lambda i: (frows[i][4], i))
                picks = [core[0]]
                sends = [i for i in core if frows[i][0] == R_SEND]
                if sends and sends[-1] != core[0]:
                    picks.append(sends[-1])
                picks.append(min(ridx, key=lambda i: (frows[i][4], i)))
                chain(sorted(picks, key=lambda i: (frows[i][4], i)))
                vs['chains'] += 1
            elif key in self.prev_unmatched_core:
                vs['reads_matched_in_previous_window_only'] += len(ridx)
        self.prev_unmatched_core = unmatched
        for i, row in enumerate(frows):
            _, L, k, tid, t, d, a, b, c, tg, cm, idn, ki = row
            self.emit_row(L, k, tid, t, d, a, b, c, tg, cm, idn, ki, flow_of.get(i, b''))

    # -- segments --------------------------------------------------------------
    def open_segment(self, index, t_lo):
        path = os.path.join(self.outdir, f'trace-{index:03d}.pftrace')
        self.seg = SegFile(path, index, self.tracks, pb.interned_data(self.names, ANN_NAMES))
        self.seg_stats = {'fence': Counter(), 'vtest': Counter()}
        self.seg_t_lo = t_lo
        self.seg_wins = []

    def close_segment(self, t_hi, last):
        """Series, events, capability and metadata for the file's time range [seg_t_lo, t_hi); close it."""
        seg, origin, lay = self.seg, self.origin, self.layout
        self.parts, self.used = [], set()
        t_lo = self.seg_t_lo
        lo, hi = bisect_left(self.ev_t, t_lo), bisect_left(self.ev_t, t_hi)
        for e in self.events[lo:hi]:
            u = lay.child(('ev', e['class']), lay.root('events', 'events (events.tsv)', 199), e['class'])
            text = e['text']
            self.used.add(u)
            self.parts.append(ev_packet(max(0, e['t_guest_ns'] - origin),
                                        T_INSTANT + UUID + varint(u) + name_field(f'{e["source"]}: {text}'[:MAX_NAME])
                                        + ann_str('text', text[:4000]) + ann_str('source', e['source'])
                                        + ann_str('t_source', e['t_source'])))
        a = bisect_left(self.sp_t, t_lo, self.sp_lo, self.sp_hi)
        b = self.sp_hi if last else bisect_left(self.sp_t, t_hi, self.sp_lo, self.sp_hi)
        sp_id, sp_t, sp_v = self.sp_id, self.sp_t, self.sp_v
        track_of = {}
        for i in range(a, b):
            sid = sp_id[i]
            u = track_of.get(sid)
            if u is None:
                u = track_of[sid] = self.series_track(sid)
                self.used.add(u)
            self.parts.append(ev_packet(sp_t[i] - origin, T_COUNTER + UUID + varint(u) + DBL + pack_d(sp_v[i])))
            if len(self.parts) >= 50_000:                  # a file can carry millions of points: write them out
                seg.write(self.used, self.parts)
                self.parts, self.used = [], set()
        seg.series_points, seg.events = b - a, hi - lo
        seg.t_lo, seg.t_hi = t_lo, t_hi
        self.capability(t_lo, t_hi)
        self.metadata(t_lo, t_hi)
        seg.write(self.used, self.parts)
        seg.w.close()

    def capability(self, t_lo, t_hi):
        layers = (self.meta.get('capability') or {}).get('layers') or {}
        for name in sorted(layers):
            state = layers[name]
            slot = self.slots.get(('cap', name))
            if slot is None:
                slot = self.slots[('cap', name)] = Slot(self.tracks, self.layout.pfview(), f'capability {name}')
            label = f'{name}: on' if state == 'on' else f'{name}: not recorded ({state})'
            self.named_slice(slot, t_lo - self.origin, max(1, t_hi - t_lo), label, [ann_str('state', str(state))])

    def window_totals(self, wids):
        out = {}
        for layer in LAYERS:
            rows = [r for w in wids for r in (self.win_by_id[w].get(layer),) if r]
            if rows:
                decl = sum(r['declared'] for r in rows if r['declared'] > 0)
                recv = sum(r['received'] for r in rows if r['declared'] > 0)
                drop = sum(r['dropped'] for r in rows)
                out[layer] = {'windows': len(rows), 'declared': decl, 'received': recv, 'dropped': drop,
                              'drop_share': drop_share(drop, decl),
                              'states': dict(Counter(r['state'] for r in rows))}
        return out

    def metadata(self, t_lo, t_hi):
        seg = self.seg
        items = [('pfview.schema', 'trace metadata v1'), ('run', self.run_name), ('session_id', self.sid),
                 ('segment', seg.index), ('segment.win_lo', seg.win_lo), ('segment.win_hi', seg.win_hi),
                 ('segment.windows', seg.nwin), ('segment.slices', seg.slices),
                 ('segment.t_lo_guest_ns', t_lo), ('segment.t_hi_guest_ns', t_hi),
                 ('segment.series_points', seg.series_points), ('segment.events', seg.events),
                 ('origin_guest_ns', self.origin), ('interval.from_guest_ns', self.T0),
                 ('interval.to_guest_ns', self.T1), ('budget.max_slices', self.budget),
                 ('series_points_outside_interval', self.sp_outside),
                 ('events_outside_interval', self.events_all - len(self.events))]
        for key in ('boot_index', 'end_class', 'entry_pid'):
            if key in self.meta:
                items.append((key, self.meta[key]))
        flat('bundle', self.meta.get('bundle') or {}, items)
        flat('capability', self.meta.get('capability') or {}, items)
        flat('counts', self.meta.get('counts') or {}, items)
        flat('drop.segment', self.window_totals(self.seg_wins), items)
        flat('drop.session', self.window_totals(self.all_wids), items)
        flat('flow_stats.segment', {k: dict(v) for k, v in self.seg_stats.items()}, items)
        flat('expanded_tgids', sorted(self.expanded), items)
        flat('filtered_kinds', dict(self.filtered), items)
        body = bytearray()
        for name, v in items:
            if v is None:
                body += ann_str(name, 'null')
            elif isinstance(v, bool):
                body += ann_str(name, 'true' if v else 'false')
            elif isinstance(v, int):
                body += ann_int(name, v)
            elif isinstance(v, float):
                body += ann_dbl(name, v)
            else:
                body += ann_str(name, str(v))
        lay = self.layout
        u = lay.child('meta', lay.pfview(), 'metadata')
        self.used.add(u)
        self.parts.append(ev_packet(max(0, t_lo - self.origin), T_INSTANT + UUID + varint(u) + name_field('metadata')
                                    + bytes(body)))

    # -- driver ------------------------------------------------------------------
    def windows_of(self, seg):
        """Yield (wid, column dict) for the windows of one storage segment inside the exported range, ascending.

        Rows of a window come in storage (time) order.  The `win` column is held (4 bytes a row); the other columns
        are streamed in blocks and the rows of each window gathered until its last row has been read, so memory is a
        block plus the few windows whose rows interleave (one window when rows are grouped by window, the usual case).
        """
        lo, hi = self.win_range or (-1, 1 << 62)
        win = self.store.segment_column(seg, 'win')
        n = len(win)
        last = dict(zip(win, range(n)))                          # window id -> index of its last row
        order = sorted(last)
        names = [name for name, _, _ in REC_COLUMNS if name != 'win']
        streams = {name: ColumnStream(os.path.join(self.store.path, 'rec', seg['name'],
                                                   f'{name}.{REC_EXT[name]}'), REC_TYPES[name]) for name in names}
        pending = {}                                             # wid -> {column: array}
        nxt = 0
        try:
            pos = 0
            while pos < n:
                m = min(self.BLOCK, n - pos)
                block = {name: s.take(m) for name, s in streams.items()}
                i = 0
                for w, run in groupby(win[pos:pos + m]):
                    ln = len(list(run))
                    if lo <= w <= hi:
                        cols = pending.get(w)
                        if cols is None:
                            cols = pending[w] = {name: array(REC_TYPES[name]) for name in names}
                        for name in names:
                            cols[name].extend(block[name][i:i + ln])
                    i += ln
                pos += m
                while nxt < len(order) and last[order[nxt]] < pos:      # next window in order is complete
                    w = order[nxt]
                    nxt += 1
                    cols = pending.pop(w, None)
                    if cols is not None:
                        cols['win'] = array('I', [w]) * len(cols['t'])
                        yield w, cols
        finally:
            for s in streams.values():
                s.close()

    def run(self):
        t_start = time.time()
        self.prepass()
        self.load_series()
        os.makedirs(self.outdir, exist_ok=True)
        for name in os.listdir(self.outdir):
            if name.startswith('trace-') and name.endswith('.pftrace'):
                os.remove(os.path.join(self.outdir, name))
        lo, hi = self.win_range or (None, None)
        self.all_wids = sorted(w for w in self.win_by_id if lo is None or lo <= w <= hi)
        pending = list(reversed(self.all_wids))      # pop() gives the next window id without records
        reports = []
        self.seg = None

        def put(wid, count):
            """Add the encoded window to the current file, cutting first when the budget is exceeded."""
            parts, used = self.parts, self.used      # close_segment reuses the buffers
            seg = self.seg
            if seg is None:
                self.open_segment(1, self.E0)
            elif seg.slices > 0 and seg.slices + count > self.budget:
                boundary = max(self.window_t0(wid), self.E0)
                self.close_segment(boundary, False)
                reports.append(self.segment_report())
                self.open_segment(seg.index + 1, boundary)
            seg = self.seg
            seg.add_window(used, parts, count, wid)
            self.seg_wins.append(wid)
            for k in ('fence', 'vtest'):
                self.stats[k].update(self.wstats[k])
                self.seg_stats[k].update(self.wstats[k])

        def empty(wid):
            self.parts, self.used, self.wcount = [], set(), 0
            self.wstats = {'fence': Counter(), 'vtest': Counter()}
            self.coverage(wid)
            put(wid, 0)

        for seg in self.store.segments():
            if lo is not None and (seg['win_hi'] < lo or seg['win_lo'] > hi):
                continue
            for wid, cw in self.windows_of(seg):
                while pending and pending[-1] < wid:
                    empty(pending.pop())
                if pending and pending[-1] == wid:
                    pending.pop()
                put_count = self.process_window(wid, cw)
                put(wid, put_count)
        while pending:
            empty(pending.pop())
        if self.seg is None:
            self.open_segment(1, self.E0)
        self.close_segment(self.E1, True)
        reports.append(self.segment_report())
        self.report = {
            'run': self.run_name, 'session_id': self.sid, 'segments': len(reports), 'files': reports,
            'wall_seconds': round(time.time() - t_start, 2), 'peak_rss_mb': round(peak_rss_mb(), 1),
            'records_read': self.rows_in, 'slices_written': self.rows_out, 'budget': self.budget,
            'flow_stats': {k: dict(v) for k, v in self.stats.items()},
            'max_lanes_one_track': self.max_lane, 'tracks': self.tracks.next_uuid - 1,
            'series_points': self.sp_hi - self.sp_lo, 'series_points_outside_interval': self.sp_outside,
            'series_points_out_of_order': self.sp_out_of_order,
            'events_total': self.events_all, 'events_kept': len(self.events),
            'expanded_tgids': sorted(self.expanded), 'origin_guest_ns': self.origin,
            'filtered_kinds': dict(self.filtered)}
        with open(os.path.join(self.outdir, 'trace-meta.json'), 'w') as f:
            json.dump(self.report, f, indent=1, sort_keys=True)
            f.write('\n')
        return [os.path.basename(r['path']) for r in reports]

    def segment_report(self):
        s = self.seg
        return {'path': s.path, 'index': s.index, 'bytes': s.w.bytes, 'packets': s.w.packets, 'slices': s.slices,
                'windows': s.nwin, 'win_lo': s.win_lo, 'win_hi': s.win_hi, 't_lo': s.t_lo, 't_hi': s.t_hi,
                'series_points': s.series_points, 'events': s.events,
                'flow_stats': {k: dict(v) for k, v in self.seg_stats.items()}}


def run(spec, root, outdir, session=None):
    """Export spec['sessions'][0] (or `session=(run, session_id)`); returns the trace file basenames."""
    spec = viewspec.load(spec)
    run_name, sid = session or (spec['sessions'][0]['run'], spec['sessions'][0]['session_id'])
    exporter = Exporter(spec, root, outdir, run_name, sid)
    names = exporter.run()
    run.last_report = exporter.report
    return names


def main(argv=None):
    import argparse
    p = argparse.ArgumentParser(prog='pfview.trace', description='export a session as Perfetto traces')
    p.add_argument('run')
    p.add_argument('session_id')
    p.add_argument('--root', default=viewspec.DEFAULT_ROOT)
    p.add_argument('--out', help='output dir (default: the spec view dir under <root>/out)')
    p.add_argument('--max-slices', type=int, default=viewspec.DEFAULT_BUDGET['max_slices'])
    p.add_argument('--top', type=int, default=viewspec.DEFAULT_TRACKS['expand_top_processes'])
    args = p.parse_args(argv)
    spec = viewspec.default(args.run, args.session_id, args.root)
    spec['budget'] = {'max_slices': args.max_slices}
    spec['tracks']['expand_top_processes'] = args.top
    spec = viewspec.load(spec)
    outdir = args.out or viewspec.view_dir(args.root, args.run, args.session_id, spec)
    for name in run(spec, args.root, outdir):
        print(os.path.join(outdir, name))
    return 0


if __name__ == '__main__':
    sys.exit(main())
