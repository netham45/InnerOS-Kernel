"""Tests for the Perfetto export (ps5/pf/pfview/pftrace.py, trace.py).

Run on kvmhost only (no scratch files on the workstation):
  cd /root/pfview/src/pf && python3 -m unittest -v /root/pfview/src/tests/pfview_trace.py
Scratch space is $PFVIEW_TEST_TMP (default /root/pfview/test-tmp).

Synthetic tests build a tiny store and decode the exported files with the minimal protobuf reader below, which
is written from the .proto files and shares no code with pftrace.py.  `RealSessions` exports the ingested
sessions under /root/pfview/store into /root/pfview/out (s6837 whole always; session 105 in segments only with
PFVIEW_TRACE_BIG=1 because it takes minutes), checks the files and prints the measured numbers.
"""

import json
import os
import shutil
import struct
import subprocess
import sys
import time
import unittest
from array import array
from collections import Counter, defaultdict

HERE = os.path.dirname(os.path.abspath(__file__))
PF_DIR = HERE
for cand in (os.path.join(HERE, '..', 'ps5', 'pf'), os.path.join(HERE, '..', 'pf'), HERE):
    if os.path.isdir(os.path.join(cand, 'pfview')):
        PF_DIR = os.path.abspath(cand)
        sys.path.insert(0, PF_DIR)
        break

from pfview import pftrace, store, trace, viewspec  # noqa: E402

TMP_ROOT = os.environ.get('PFVIEW_TEST_TMP', '/root/pfview/test-tmp')
ROOT = '/root/pfview'
RUN = 'collect-pf95b-20261214T222032Z'
S6837 = 'b3-p6837-2805240'
S105 = 'b0-p105-486865'
SERIES_ROOT = 'series (counters by family)'


def scratch(name):
    path = os.path.join(TMP_ROOT, name)
    if os.path.exists(path):
        shutil.rmtree(path)
    os.makedirs(path)
    return path


# ---------------------------------------------------------------- protobuf reader

def rd_varint(b, i):
    r = s = 0
    while True:
        x = b[i]
        i += 1
        r |= (x & 0x7F) << s
        if x < 0x80:
            return r, i
        s += 7


def parse(b, i=0, end=None):
    """Yield (field number, wire type, value) of one message; value is an int or bytes."""
    end = len(b) if end is None else end
    while i < end:
        key, i = rd_varint(b, i)
        f, wt = key >> 3, key & 7
        if wt == 0:
            v, i = rd_varint(b, i)
        elif wt == 1:
            v, i = b[i:i + 8], i + 8
        elif wt == 2:
            n, i = rd_varint(b, i)
            v, i = b[i:i + n], i + n
        elif wt == 5:
            v, i = b[i:i + 4], i + 4
        else:
            raise ValueError(f'wire type {wt} at {i}')
        yield f, wt, v
    if i != end:
        raise ValueError('message overruns its length')


def u64(raw):
    return int.from_bytes(raw, 'little')


def ann_value(b):
    out = {}
    for f, wt, v in parse(b):
        if f == 1:
            out['name_iid'] = v
        elif f == 10:
            out['name'] = v.decode()
        elif f == 3:
            out['value'] = v
        elif f == 4:
            out['value'] = v if v < 1 << 63 else v - (1 << 64)
        elif f == 5:
            out['value'] = struct.unpack('<d', v)[0]
        elif f == 6:
            out['value'] = v.decode()
        else:
            raise AssertionError(f'unexpected DebugAnnotation field {f}')
    return out


class Decoded:
    """Everything the checks need from one .pftrace; raises on any structural violation."""

    def __init__(self, path, track_sample=1):
        self.path = path
        self.size = os.path.getsize(path)
        self.packets = 0
        self.event_names = {}
        self.ann_names = {}
        self.desc = {}                      # uuid -> dict
        self.counts = Counter()             # TrackEvent type -> n
        self.by_track = defaultdict(list)   # uuid -> [(ts, arrival, type)] for sampled tracks
        self.flow = defaultdict(lambda: [0, 0])      # id -> [events carrying it, terminating events]
        self.meta = {}                      # annotations of the metadata instant
        self.named_slices = Counter()       # (track name, slice name) for events named by plain string
        self.kind_events = 0                # begin + instant events named by an interned event name
        self.used_names = set()
        self.counter_vals = defaultdict(list)
        self.first_flags = None
        self.track_sample = track_sample
        with open(path, 'rb') as f:
            data = f.read()
        i, n, index = 0, len(data), 0
        while i < n:
            assert data[i] == 0x0A, f'bad packet framing at {i}'
            ln, j = rd_varint(data, i + 1)
            self._packet(data[j:j + ln], index)
            i = j + ln
            index += 1
        assert i == n
        self.packets = index

    def _packet(self, body, index):
        ts = seq = flags = te = td = it = None
        for f, wt, v in parse(body):
            if f == 8:
                ts = v
            elif f == 10:
                seq = v
            elif f == 11:
                te = v
            elif f == 12:
                it = v
            elif f == 13:
                flags = v
            elif f == 60:
                td = v
            else:
                raise AssertionError(f'unexpected TracePacket field {f}')
        assert seq == 1, 'every packet is on sequence 1'
        if index == 0:
            self.first_flags = flags
            assert flags == 1 and it is not None, 'the first packet clears state and carries the interned names'
        else:
            assert flags in (None, 0, 2), flags
        if it is not None:
            for f, wt, v in parse(it):
                inner = {a: c for a, _, c in parse(v)}
                if f == 2:
                    self.event_names[inner[1]] = inner[2].decode()
                elif f == 3:
                    self.ann_names[inner[1]] = inner[2].decode()
                else:
                    raise AssertionError(f'unexpected InternedData field {f}')
        if td is not None:
            self._descriptor(td)
        if te is not None:
            assert ts is not None and ts >= 0, 'track events carry a non-negative timestamp'
            self._event(ts, te, index)

    def _descriptor(self, b):
        d = {}
        for f, wt, v in parse(b):
            if f == 1:
                d['uuid'] = v
            elif f == 2:
                d['name'] = v.decode()
            elif f == 3:
                d['process'] = {a: (c.decode() if a == 6 else c) for a, _, c in parse(v)}
            elif f == 4:
                d['thread'] = {a: (c.decode() if a == 5 else c) for a, _, c in parse(v)}
            elif f == 5:
                d['parent'] = v
            elif f == 8:
                d['counter'] = {a: (c.decode() if a == 6 else c) for a, _, c in parse(v)}
            elif f == 11:
                d['child_ordering'] = v
            elif f == 12:
                d['rank'] = v
            elif f == 14:
                d['description'] = v.decode()
            else:
                raise AssertionError(f'unexpected TrackDescriptor field {f}')
        u = d['uuid']
        assert u not in self.desc, f'descriptor {u} declared twice in one file'
        if 'parent' in d:
            assert d['parent'] in self.desc, f'parent {d["parent"]} of {u} not declared before it'
        self.desc[u] = d

    def _event(self, ts, b, index):
        typ = uuid = name_iid = name = dval = None
        flows, terms, anns = [], [], []
        for f, wt, v in parse(b):
            if f == 9:
                typ = v
            elif f == 11:
                uuid = v
            elif f == 10:
                name_iid = v
            elif f == 23:
                name = v.decode()
            elif f == 44:
                dval = struct.unpack('<d', v)[0]
            elif f == 47:
                flows.append(u64(v))
            elif f == 48:
                terms.append(u64(v))
            elif f == 4:
                anns.append(ann_value(v))
            else:
                raise AssertionError(f'unexpected TrackEvent field {f}')
        assert typ in (1, 2, 3, 4), typ
        assert uuid in self.desc, f'event on undeclared track {uuid}'
        self.counts[typ] += 1
        if typ == 4:
            assert dval is not None and 'counter' in self.desc[uuid], 'counter values go to counter tracks'
            self.counter_vals[uuid].append(dval)
            return
        for a in anns:
            if 'name_iid' in a:
                assert a['name_iid'] in self.ann_names, 'annotation names are interned'
        if typ in (1, 3):
            if name_iid is not None:
                assert name_iid in self.event_names, f'name_iid {name_iid} is interned'
                self.kind_events += 1
                self.used_names.add(self.event_names[name_iid])
            else:
                assert name is not None
                self.named_slices[(self.desc[uuid].get('name'), name)] += 1
        if typ == 3 and name == 'metadata':
            self.meta = {a['name']: a['value'] for a in anns if 'name' in a}
        for fid in flows:
            self.flow[fid][0] += 1
        for fid in terms:
            self.flow[fid][1] += 1
        if self.track_sample == 1 or uuid % self.track_sample == 0:
            self.by_track[uuid].append((ts, index, typ))

    # -- invariants ------------------------------------------------------------
    def check_slices(self):
        """Per sampled track, sorted by (timestamp, arrival): begin and end alternate (no overlap, no nesting)."""
        for uuid, evs in self.by_track.items():
            depth = 0
            for ts, _, typ in sorted(evs):
                if typ == 1:
                    depth += 1
                    assert depth == 1, f'overlapping slices on {self.desc[uuid].get("name")} at {ts}'
                elif typ == 2:
                    depth -= 1
                    assert depth == 0, f'unbalanced end on {self.desc[uuid].get("name")} at {ts}'
            assert depth == 0, f'unterminated slice on {self.desc[uuid].get("name")}'

    def check_flows(self):
        for fid, (n, terms) in self.flow.items():
            assert terms == 1 and n + terms >= 2, f'flow {fid}: {n} flow events + {terms} terminating'

    def path_names(self, uuid):
        out = []
        while uuid is not None:
            d = self.desc[uuid]
            out.append(d.get('name', ''))
            uuid = d.get('parent')
        return list(reversed(out))

    def children(self, uuid):
        return [u for u, x in self.desc.items() if x.get('parent') == uuid]

    def named(self, name):
        return [u for u, x in self.desc.items() if x.get('name') == name]

    def series_points(self):
        roots = set(self.named(SERIES_ROOT))
        return sum(len(v) for u, v in self.counter_vals.items()
                   if self.desc[self.desc[u]['parent']].get('parent') in roots)


# ------------------------------------------------------------ pftrace unit tests

class WriterTests(unittest.TestCase):
    """Field numbers as in perfetto's perfetto_trace.proto (checked against the file on GitHub main)."""

    def test_varints(self):
        for n in (0, 1, 127, 128, 300, 1 << 32, (1 << 64) - 1):
            self.assertEqual(rd_varint(pftrace.varint(n), 0), (n, len(pftrace.varint(n))))
        self.assertEqual(rd_varint(pftrace.varint(-1), 0)[0], (1 << 64) - 1)
        self.assertEqual(pftrace.varint(300), b'\xac\x02')

    def test_track_event_fields(self):
        ann = pftrace.debug_annotation(name_iid=7, uint=1 << 63)
        te = pftrace.track_event(pftrace.SLICE_BEGIN, 99, name_iid=5, flow_ids=(3,), terminating_flow_ids=(4,),
                                 annotations=[ann])
        got = list(parse(te))
        self.assertIn((9, 0, 1), got)                              # type
        self.assertIn((11, 0, 99), got)                            # track_uuid
        self.assertIn((10, 0, 5), got)                             # name_iid
        self.assertIn((47, 1, (3).to_bytes(8, 'little')), got)     # flow_ids is fixed64
        self.assertIn((48, 1, (4).to_bytes(8, 'little')), got)     # terminating_flow_ids is fixed64
        self.assertIn((4, 2, ann), got)                            # debug_annotations
        self.assertEqual({f: v for f, _, v in parse(ann)}, {1: 7, 3: 1 << 63})
        te2 = pftrace.track_event(pftrace.COUNTER, 5, double_counter_value=1.5, name='x')
        self.assertEqual({f: wt for f, wt, _ in parse(te2)}, {9: 0, 11: 0, 44: 1, 23: 2})
        te3 = pftrace.track_event(pftrace.COUNTER, 5, counter_value=-2)
        self.assertEqual([v for f, wt, v in parse(te3) if f == 30], [(1 << 64) - 2])

    def test_descriptor_fields(self):
        td = pftrace.track_descriptor(
            10, parent_uuid=9, name='n', process=pftrace.process_descriptor(42, 'proc'),
            thread=pftrace.thread_descriptor(42, 43, 'thr'), counter=pftrace.counter_descriptor('ms'),
            child_ordering=pftrace.ORDER_EXPLICIT, sibling_order_rank=-3, description='d')
        got = {f: v for f, wt, v in parse(td)}
        self.assertEqual((got[1], got[5], got[2], got[11], got[14]), (10, 9, b'n', 3, b'd'))
        self.assertEqual(got[12], (1 << 64) - 3)
        self.assertEqual({f: v for f, _, v in parse(got[3])}, {1: 42, 6: b'proc'})
        self.assertEqual({f: v for f, _, v in parse(got[4])}, {1: 42, 2: 43, 5: b'thr'})
        self.assertEqual({f: v for f, _, v in parse(got[8])}, {6: b'ms'})

    def test_packet_framing(self):
        data = (pftrace.packet(interned=pftrace.interned_data({1: 'a'}, {2: 'b'}), flags=1)
                + pftrace.packet(timestamp=5, track_event_=pftrace.track_event(3, 1, name='x')))
        pkts, i = [], 0
        while i < len(data):
            self.assertEqual(data[i], 0x0A)
            ln, j = rd_varint(data, i + 1)
            pkts.append({f: v for f, _, v in parse(data[j:j + ln])})
            i = j + ln
        self.assertEqual(sorted(pkts[0]), [10, 12, 13])
        self.assertEqual(sorted(pkts[1]), [8, 10, 11, 13])
        self.assertEqual(pkts[1][13], 2)
        names = {f: v for f, _, v in parse(pkts[0][12])}
        self.assertEqual(names[2], pftrace.f_varint(1, 1) + pftrace.f_str(2, 'a'))
        self.assertEqual(names[3], pftrace.f_varint(1, 2) + pftrace.f_str(2, 'b'))


# --------------------------------------------------------- synthetic store export

K_CORE = {1: 'THR', 2: 'THR_CPU', 1040: 'GPU_WORKER', 1026: 'GPU_JOB_HEADER', 1056: 'GPU_VTEST_SEND',
          1064: 'GPU_JOB_VTEST', 1284: 'DRM_VQ_QUEUED', 1296: 'DRM_FENCE_SIGNAL', 1500: 'SYS_CALL', 1501: 'SYS_WAIT'}
K_GPUD = {4096: 'GPUD_VTEST_READ', 4097: 'GPUD_VTEST_DISPATCH', 5360: 'THR_CPU'}
STRINGS = ['', 'game', 'helper', 'core-gpu-worker', 'ring-worker', 'worker-thr', 'other']
U64 = (1 << 64) - 1
BASE = 1_000_000_000_000
NWIN = 6
ROWS_PER_WINDOW = 23           # synthetic rows per window
THR_PER_WINDOW = 4             # of which THR_CPU (counters, not slices)
SLICES_PER_WINDOW = ROWS_PER_WINDOW - THR_PER_WINDOW


def rec(layer, kind, t, dur=0, tid=0, a=0, b=0, c=0, tgid=0, comm=0, ident=0):
    return dict(layer=layer, kind=kind, t=t, dur=dur, tid=tid, a=a, b=b, c=c, tgid=tgid, comm=comm, ident=ident)


def synthetic_store(root, rotate_points=0):
    """Windows 10..15 (4 s apart), run r1 session b0-p1-1; `rotate_points` stores the points out of time order."""
    w = store.StoreWriter(root, 'r1', 'b0-p1-1')
    for n in range(NWIN):
        wid, t0 = 10 + n, BASE + n * 4_000_000_000
        f = 100 + n
        core = ((5 + n) << 32) | 77            # core request id; the gpud side has serial - 1
        gpud = ((4 + n) << 32) | 77
        rows = [
            # tgid 50 (expanded): overlapping slices of one (tid, kind) -> a second lane; a gap slice; an instant
            rec(0, 1500, t0 + 1000, 5000, tid=501, a=1, b=2, c=U64, tgid=50, comm=1),
            rec(0, 1500, t0 + 3000, 5000, tid=501, a=3, tgid=50, comm=1),
            rec(0, 1500, t0 + 8000, 100, tid=501, tgid=50, comm=1),
            rec(0, 1501, t0 + 2000, 0, tid=501, tgid=50, comm=1),
            # tgid 60 (aggregated): two threads at the same time
            rec(0, 1500, t0 + 1000, 400, tid=601, tgid=60, comm=2),
            rec(0, 1500, t0 + 1100, 400, tid=602, tgid=60, comm=2),
            # host role thread; THR_CPU of tgid 50 (two threads sum to 30 %, one has no baseline); gpud THR_CPU
            rec(0, 1040, t0 + 500, 900, tid=7001, comm=3),
            rec(0, 2, t0, 125_000_000, tid=9001, a=256, b=25_000_000, tgid=50, comm=1),
            rec(0, 2, t0, 125_000_000, tid=9002, a=256, b=12_500_000, tgid=50, comm=1),
            rec(0, 2, t0, 125_000_000, tid=9003, a=256, b=U64, tgid=50, comm=1),
            rec(1, 5360, t0, 125_000_000, tid=8001, a=8, b=125_000_000, comm=4),
            # unattributed (ident 3), unresolved (ident 4), a guest-tid kind without a process (tgid 0)
            rec(0, 1, t0 + 10, 0, ident=3),
            rec(0, 1500, t0 + 20, 10, tid=424242, ident=4),
            rec(0, 1500, t0 + 30, 10, tid=77, comm=6),
            # fence chain: VQ -> JOB_HEADER -> FENCE_SIGNAL, plus a lone fence event
            rec(0, 1284, t0 + 100, 0, tid=501, b=f, tgid=50, comm=1),
            rec(0, 1026, t0 + 200, 0, tid=7001, a=5, c=f, comm=3),
            rec(0, 1296, t0 + 300, 0, tid=501, a=f, tgid=50, comm=1),
            rec(0, 1296, t0 + 310, 0, tid=501, a=999_999, tgid=50, comm=1),
            # vtest request: job, two sends, a matching read and an unmatched read
            rec(0, 1064, t0 + 400, 0, tid=7001, a=3, b=core, comm=3),
            rec(0, 1056, t0 + 410, 50, tid=7001, a=core, comm=3),
            rec(0, 1056, t0 + 500, 50, tid=7001, a=core, comm=3),
            rec(1, 4096, t0 + 600, 90, tid=8001, a=gpud, comm=4),
            rec(1, 4096, t0 + 700, 90, tid=8001, a=(1 << 40) | 5, comm=4),
        ]
        assert len(rows) == ROWS_PER_WINDOW
        cols = {name: array(code) for name, code, _ in store.REC_COLUMNS}
        for r in sorted(rows, key=lambda r: r['t']):
            for name in cols:
                cols[name].append(wid if name == 'win' else r[name])
        lap = n % 2
        w.add_window((0, wid), cols, [
            (wid, 'core', t0, t0 + 125_000_000, 100, 98 if lap else 100, 2 if lap else 0, 0, 1, 0, 0, 0,
             'partial-lap' if lap else 'complete'),
            (wid, 'gpud', t0, t0 + 125_000_000, 10, 10, 0, 0, 1, 0, 0, 0, 'complete')])
    w.add_identity([(7001, 0, 0, 'core-gpu-worker', 10, 15, 'thr_record'),
                    (0, 50, 50, 'oldname', 5, 9, 'line'), (0, 50, 50, 'game', 10, 15, 'line'),
                    (501, 501, 50, 'game-main', 10, 15, 'line')])
    w.add_events([(BASE + 1_000_000, 'prefix', 'journal', 'guest-process', 'hello'),
                  (BASE + 9_000_000_000, 'journal', 'kernel', 'guest-console', 'x\ty'),
                  (BASE - 50_000_000_000, 'prefix', 'lap', 'main', 'outside the interval')])
    w.set_series_table([(0, 'fam a', '', 'x', 'gauge', 'ms', 'rule'), (1, 'fam a', 'k', 'y', 'counter', '', 'rule'),
                        (2, 'fam b', '', 'z', 'gauge', '', 'rule')])
    pts = [(0, BASE - 5_000_000_000, -1.0, 0)]                      # before the session: dropped
    for n in range(20):
        pts += [(0, BASE + n * 1_000_000_000, float(n), 0), (1, BASE + n * 1_000_000_000 + 5, n * 2.0, 1)]
    pts.append((2, BASE + 2_500_000_000, 0.5, 0))
    pts.sort(key=lambda p: p[1])
    w.add_points(pts[rotate_points:] + pts[:rotate_points])
    meta = {'run': 'r1', 'session_id': 'b0-p1-1', 'bundle': {'kernel': 'v1', 'verified': True},
            'capability': {'layers': {'core': 'on', 'hcpu': 'enabled-but-failed', 'radv': 'on'}, 'hcpu_start_rc': 22},
            'counts': {'lost_lines': 3}}
    kinds = {'core': {str(k): {'name': v, 'doc': ''} for k, v in K_CORE.items()},
             'gpud': {str(k): {'name': v, 'doc': ''} for k, v in K_GPUD.items()},
             'comp': {str(k): {'name': v, 'doc': ''} for k, v in K_GPUD.items()}}
    return w.finalize(meta, kinds, STRINGS)


def export(root, outdir, budget=2_000_000, top=1, **tracks):
    spec = viewspec.default('r1', 'b0-p1-1', root)
    spec['budget'] = {'max_slices': budget}
    spec['tracks'].update(tracks, expand_top_processes=top)
    names = trace.run(spec, root, outdir)
    return names, trace.run.last_report


class SyntheticExport(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.root = scratch('trace-root')
        synthetic_store(os.path.join(cls.root, 'store'))
        cls.names, cls.rep = export(cls.root, os.path.join(cls.root, 'out'))
        cls.d = Decoded(os.path.join(cls.root, 'out', cls.names[0]))

    def test_one_file_with_every_record_once(self):
        d, rep = self.d, self.rep
        self.assertEqual(self.names, ['trace-001.pftrace'])
        d.check_slices()
        d.check_flows()
        self.assertEqual(d.size, rep['files'][0]['bytes'])
        self.assertEqual(rep['records_read'], NWIN * ROWS_PER_WINDOW)
        self.assertEqual(rep['slices_written'], NWIN * SLICES_PER_WINDOW)
        self.assertEqual(d.kind_events, NWIN * SLICES_PER_WINDOW)          # slices begin + instants, THR_CPU excluded
        self.assertNotIn('THR_CPU', d.used_names)
        self.assertEqual(d.meta['segment.slices'], rep['slices_written'])

    def test_tracks_and_lanes(self):
        d = self.d
        game = [u for u, x in d.desc.items() if x.get('process', {}).get(1) == 50]
        self.assertEqual(len(game), 1)
        self.assertEqual(d.desc[game[0]]['process'][6], 'oldname > game')       # leader comm intervals
        threads = [u for u in d.children(game[0]) if 'thread' in d.desc[u]]
        self.assertEqual([d.desc[u]['name'] for u in threads], ['game-main [501]'])
        self.assertEqual(sorted(d.desc[u]['name'] for u in d.children(threads[0])),
                         ['DRM_FENCE_SIGNAL', 'DRM_VQ_QUEUED', 'SYS_CALL', 'SYS_CALL #2', 'SYS_WAIT'])
        # tgid 60 is aggregated: one 'all threads' track and a second lane for the concurrent thread
        p60 = [u for u, x in d.desc.items() if x.get('process', {}).get(1) == 60]
        self.assertEqual(sorted(d.desc[u]['name'] for u in d.children(p60[0])), ['all threads', 'all threads #2'])
        names = {x.get('name') for x in d.desc.values()}
        self.assertIn('core host threads', names)
        self.assertIn('core-gpu-worker [bsd 7001]', names)
        self.assertIn('ring-worker [bsd 8001]', names)
        self.assertIn('unattributed (kind has no thread)', names)
        self.assertIn('core tid 424242', names)
        self.assertIn('guest threads without a process (tgid 0)', names)
        self.assertEqual(self.rep['max_lanes_one_track'], 2)
        self.assertEqual(self.rep['expanded_tgids'], [50])

    def test_thr_cpu_counter_sums_the_threads_of_a_process(self):
        d = self.d
        cpu = [u for u, x in d.desc.items() if x.get('name', '').startswith('THR_CPU')]
        owners = {d.path_names(u)[-2] for u in cpu}
        self.assertEqual(owners, {'oldname > game [50]', 'ring-worker [bsd 8001]'})
        by_owner = {d.path_names(u)[-2]: d.counter_vals[u] for u in cpu}
        # 20 % + 10 % (no-baseline sample skipped), each followed by a terminating 0 at the window end, so the
        # counter does not hold its value until the next window
        self.assertEqual(by_owner['oldname > game [50]'], [30.0, 0.0] * NWIN)
        self.assertEqual(by_owner['ring-worker [bsd 8001]'], [100.0, 0.0] * NWIN)
        self.assertEqual(d.desc[cpu[0]]['counter'][6], '%')

    def test_flows_and_match_rates(self):
        d, fs = self.d, self.rep['flow_stats']
        self.assertEqual(dict(fs['fence']), {'chains': 6, 'vq': 6, 'vq_with_header': 6, 'vq_with_fence_event': 6,
                                             'header': 6, 'header_with_vq': 6, 'fence_event': 12,
                                             'fence_event_with_vq_or_header': 6})
        self.assertEqual(dict(fs['vtest']), {'chains': 6, 'core_requests': 6, 'core_requests_matched': 6,
                                             'reads': 12, 'reads_matched': 6})
        self.assertEqual(len(d.flow), 12)
        for fid, (n, term) in d.flow.items():
            self.assertEqual((n, term), (2, 1))       # two events carry the id, the last one terminates it

    def test_coverage_capability_metadata(self):
        d, m = self.d, self.d.meta
        cov = Counter()
        for (track, name), n in d.named_slices.items():
            if track.startswith('coverage'):
                cov[(track, name)] += n
        self.assertEqual(cov, {('coverage core', 'complete'): 3, ('coverage core', 'partial-lap'): 3,
                               ('coverage gpud', 'complete'): 6})
        cap = {s for (t, s) in d.named_slices if t.startswith('capability')}
        self.assertEqual(cap, {'core: on', 'radv: on', 'hcpu: not recorded (enabled-but-failed)'})
        self.assertEqual(m['bundle.kernel'], 'v1')
        self.assertEqual(m['capability.layers.hcpu'], 'enabled-but-failed')
        self.assertEqual(m['capability.hcpu_start_rc'], 22)
        self.assertEqual((m['drop.session.core.dropped'], m['drop.session.core.declared']), (6, 600))
        self.assertAlmostEqual(m['drop.session.core.drop_share'], 1 / 101)   # dropped / (declared + dropped)
        self.assertEqual(m['drop.session.core.states.partial-lap'], 3)
        self.assertEqual(m['events_outside_interval'], 0)           # whole session: the pre-window event and point are on the axis
        self.assertEqual(m['series_points_outside_interval'], 0)
        self.assertEqual(m['flow_stats.segment.vtest.reads_matched'], 6)
        self.assertEqual(m['expanded_tgids'], '[50]')
        # a layer that was not recorded gets no counter track at all, never a zero
        self.assertFalse([x for x in d.desc.values() if 'hcpu' in x.get('name', '') and 'counter' in x])

    def test_series_and_events(self):
        d = self.d
        fams = {d.desc[u]['name']: u for u in d.children(d.named(SERIES_ROOT)[0])}
        self.assertEqual(sorted(fams), ['fam a', 'fam b'])
        pts = {d.desc[u]['name']: len(d.counter_vals[u]) for u in d.children(fams['fam a'])}
        self.assertEqual(pts, {'x [ms]': 21, 'k y': 20})      # whole session: the point 5 s before the first window is on the axis now
        self.assertEqual(d.series_points(), 42)
        self.assertEqual(sorted(d.desc[u]['name'] for u in d.children(d.named('events (events.tsv)')[0])),
                         ['journal', 'kernel', 'lap'])
        self.assertEqual(self.rep['events_kept'], 3)      # whole session: the pre-window lap event is kept


class SeriesOutOfOrder(unittest.TestCase):
    def test_points_out_of_time_order_are_merged(self):
        root = scratch('trace-series-order')
        synthetic_store(os.path.join(root, 'store'), rotate_points=10)
        names, rep = export(root, os.path.join(root, 'out'))
        self.assertEqual(rep['series_points_out_of_order'], 1)
        d = Decoded(os.path.join(root, 'out', names[0]))
        self.assertEqual(d.series_points(), 42)
        fam_a = d.named('fam a')[0]
        x = [u for u in d.children(fam_a) if d.desc[u]['name'] == 'x [ms]'][0]
        self.assertEqual(d.counter_vals[x], [-1.0] + [float(n) for n in range(20)])   # incl. the pre-window point


class SyntheticCut(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.root = scratch('trace-cut')
        synthetic_store(os.path.join(cls.root, 'store'))

    def test_cut_by_budget_is_self_contained(self):
        _, whole = export(self.root, os.path.join(self.root, 'out-whole'))
        budget = 3 * SLICES_PER_WINDOW // 2 + 1
        names, rep = export(self.root, os.path.join(self.root, 'out-cut'), budget=budget)
        self.assertEqual(names, [f'trace-{i:03d}.pftrace' for i in range(1, len(names) + 1)])
        self.assertEqual(len(names), NWIN)         # budget holds one window, never two
        total, wins = Counter(), []
        for name, info in zip(names, rep['files']):
            d = Decoded(os.path.join(self.root, 'out-cut', name))      # raises when not self-contained
            d.check_slices()
            d.check_flows()
            self.assertLessEqual(info['slices'], budget)
            self.assertEqual(d.meta['segment.slices'], info['slices'])
            self.assertEqual(d.kind_events, info['slices'])
            self.assertEqual(len(d.flow), 2)           # one fence chain and one vtest chain per window
            total['series'] += d.series_points()
            total['events'] += info['events']
            total['cov'] += sum(n for (t, s), n in d.named_slices.items() if t.startswith('coverage'))
            wins.append((info['win_lo'], info['win_hi']))
        self.assertEqual(sum(i['slices'] for i in rep['files']), whole['slices_written'])
        self.assertEqual((total['series'], total['events'], total['cov']), (42, 3, 2 * NWIN))
        self.assertEqual(wins, [(10 + i, 10 + i) for i in range(NWIN)])
        self.assertEqual(rep['flow_stats'], whole['flow_stats'])

    def test_two_windows_per_file(self):
        names, rep = export(self.root, os.path.join(self.root, 'out-two'), budget=2 * SLICES_PER_WINDOW)
        self.assertEqual([(i['win_lo'], i['win_hi'], i['slices']) for i in rep['files']],
                         [(10, 11, 2 * SLICES_PER_WINDOW), (12, 13, 2 * SLICES_PER_WINDOW),
                          (14, 15, 2 * SLICES_PER_WINDOW)])
        times = [(i['t_lo'], i['t_hi']) for i in rep['files']]
        for (a, b), (c, e) in zip(times, times[1:]):
            self.assertEqual(b, c, 'time ranges of consecutive files tile the interval')
        self.assertEqual(times[0][0], rep['origin_guest_ns'])

    def test_stale_files_removed_and_oversized_window(self):
        out = os.path.join(self.root, 'out-stale')
        os.makedirs(out)
        for name, text in (('trace-009.pftrace', b'x'), ('overview.svg', b'keep')):
            with open(os.path.join(out, name), 'wb') as f:
                f.write(text)
        names, rep = export(self.root, out, budget=1)
        self.assertEqual(len(names), NWIN)         # each window above the budget gets its own file, none dropped
        self.assertEqual(sorted(n for n in os.listdir(out) if n.startswith('trace-')),
                         sorted(names + ['trace-meta.json']))
        self.assertTrue(os.path.exists(os.path.join(out, 'overview.svg')))

    def test_kind_filter_and_sub_interval(self):
        out = os.path.join(self.root, 'out-sub')
        spec = viewspec.default('r1', 'b0-p1-1', self.root)
        spec['tracks']['exclude_kinds'] = ['SYS_CALL', 'DRM_VQ_QUEUED']
        spec['t_from_ns'], spec['t_to_ns'] = BASE + 4_000_000_000 + 1, BASE + 12_000_000_000
        spec = viewspec.load(spec)
        names = trace.run(spec, self.root, out)
        rep = trace.run.last_report
        d = Decoded(os.path.join(out, names[0]))
        d.check_slices()
        self.assertTrue({'SYS_CALL', 'DRM_VQ_QUEUED'}.isdisjoint(d.used_names))
        self.assertEqual(set(rep['filtered_kinds']), {'SYS_CALL', 'DRM_VQ_QUEUED'})
        self.assertEqual((d.meta['segment.win_lo'], d.meta['segment.win_hi']), (11, 12))
        self.assertEqual(d.meta['interval.from_guest_ns'], spec['t_from_ns'])
        self.assertEqual(rep['records_read'], 2 * ROWS_PER_WINDOW)
        self.assertEqual(d.kind_events, 2 * (SLICES_PER_WINDOW - 7 - 1))   # minus 7 SYS_CALL rows and the VQ row


class InterleavedWindows(unittest.TestCase):
    """Windows whose rows interleave in time are not contiguous in storage: the loader must bucket them."""

    def test_rows_regrouped_per_window(self):
        root = scratch('trace-interleaved')
        w = store.StoreWriter(os.path.join(root, 'store'), 'r1', 'b0-p1-1')
        for wid, times in ((1, (100, 300, 500)), (2, (200, 400, 600))):
            cols = {name: array(code) for name, code, _ in store.REC_COLUMNS}
            for t in times:
                for name in cols:
                    cols[name].append({'win': wid, 'layer': 0, 'kind': 1500, 't': BASE + t, 'dur': 50, 'tid': 5,
                                       'a': wid, 'tgid': 0, 'comm': 0}.get(name, 0))
            w.add_window((0, wid), cols, [(wid, 'core', BASE, BASE + 1000, 3, 3, 0, 0, 1, 0, 0, 0, 'complete')])
        kinds = {'core': {'1500': {'name': 'SYS_CALL', 'doc': ''}}, 'gpud': {}, 'comp': {}}
        w.finalize({'run': 'r1', 'session_id': 'b0-p1-1', 'capability': {}}, kinds, [''])
        exp = trace.Exporter(viewspec.default('r1', 'b0-p1-1', root), root, os.path.join(root, 'out'), 'r1', 'b0-p1-1')
        seg = exp.store.segments()[0]
        got = [(wid, list(cw['t']), list(cw['a'])) for wid, cw in exp.windows_of(seg)]
        self.assertEqual(got, [(1, [BASE + 100, BASE + 300, BASE + 500], [1, 1, 1]),
                               (2, [BASE + 200, BASE + 400, BASE + 600], [2, 2, 2])])
        names, rep = export(root, os.path.join(root, 'out'))
        self.assertEqual((rep['records_read'], rep['slices_written']), (6, 6))
        d = Decoded(os.path.join(root, 'out', names[0]))
        d.check_slices()
        self.assertEqual(d.kind_events, 6)


# ---------------------------------------------------------------- real sessions

def real_export(session, budget):
    """Export through the CLI entry in a child process so wall time and peak RSS are the export's alone."""
    spec = viewspec.default(RUN, session, ROOT)
    outdir = viewspec.view_dir(ROOT, RUN, session, spec)
    t0 = time.time()
    res = subprocess.run([sys.executable, '-m', 'pfview.trace', RUN, session, '--max-slices', str(budget)],
                         capture_output=True, text=True, cwd=PF_DIR)
    if res.returncode:
        raise AssertionError(res.stderr[-2000:])
    with open(os.path.join(outdir, 'trace-meta.json')) as f:
        return outdir, json.load(f), time.time() - t0


def expected_slice_count(session):
    """Independent count: every record of a kind other than THR_CPU is a slice or an instant."""
    st = store.Store(os.path.join(ROOT, 'store', RUN, session))
    kinds = st.kinds()
    thr = {(i, int(k)) for i, layer in enumerate(('core', 'gpud', 'comp')) for k, v in kinds[layer].items()
           if v['name'] == 'THR_CPU'}
    total = 0
    for _, cols in st.iter_segments(['layer', 'kind']):
        for (L, k), n in Counter(zip(cols['layer'], cols['kind'])).items():
            if (L, k) not in thr:
                total += n
    return total


@unittest.skipUnless(os.path.isdir(os.path.join(ROOT, 'store', RUN, S6837)), 'needs the ingested stores on kvmhost')
class RealSessions(unittest.TestCase):
    def test_s6837_whole(self):
        outdir, rep, wall = real_export(S6837, 2_000_000)
        self.assertEqual(rep['segments'], 1)
        d = Decoded(os.path.join(outdir, 'trace-001.pftrace'))
        d.check_slices()
        d.check_flows()
        want = expected_slice_count(S6837)
        self.assertEqual(rep['records_read'], 963_706)
        self.assertEqual((rep['slices_written'], d.kind_events), (want, want))
        self.assertEqual(d.size, rep['files'][0]['bytes'])
        windows = store.Store(os.path.join(ROOT, 'store', RUN, S6837)).windows()
        for layer in ('core', 'gpud', 'comp'):
            got = sum(n for (t, s), n in d.named_slices.items()
                      if t.startswith(f'coverage {layer}') and not s.startswith('absent'))
            self.assertEqual(got, sum(1 for r in windows if r['layer'] == layer))
        self.assertEqual(d.meta['bundle.kernel'], 'v0.1.72-pf76')
        self.assertEqual(d.meta['capability.layers.hcpu'], 'enabled-but-failed')
        self.assertTrue(any(s.startswith('hcpu: not recorded') for (t, s) in d.named_slices))
        v = rep['flow_stats']['vtest']
        self.assertGreater(v['reads_matched'] / v['reads'], 0.9)
        self.assertNotIn('reads_matched_if_unshifted', v)           # the unshifted serial matches nothing
        print(f'\ns6837 whole: {rep["segments"]} file, {d.size / 1e6:.1f} MB, {rep["slices_written"]} slices, '
              f'{rep["series_points"]} series points, {rep["tracks"]} tracks, wall {wall:.1f} s, '
              f'peak RSS {rep["peak_rss_mb"]} MB')
        print('  flow match:', json.dumps(rep['flow_stats']))

    @unittest.skipUnless(os.environ.get('PFVIEW_TRACE_BIG') and os.path.isdir(os.path.join(ROOT, 'store', RUN, S105)),
                         'set PFVIEW_TRACE_BIG=1 (session 105 takes minutes)')
    def test_s105_segments(self):
        outdir, rep, wall = real_export(S105, 2_000_000)
        self.assertGreater(rep['segments'], 1)
        self.assertEqual(rep['records_read'], 30_126_561)
        self.assertEqual(rep['slices_written'], expected_slice_count(S105))
        wins, sizes = [], []
        for info in rep['files']:
            self.assertTrue(info['slices'] <= 2_000_000 or info['windows'] == 1)
            self.assertEqual(os.path.getsize(info['path']), info['bytes'])
            wins.append((info['win_lo'], info['win_hi']))
            sizes.append(info['bytes'])
        for (a, b), (c, e) in zip(wins, wins[1:]):
            self.assertLess(b, c)
        for info in (rep['files'][0], rep['files'][-1]):     # first and last decoded in full, 1/5 of the tracks checked
            d = Decoded(info['path'], track_sample=5)
            d.check_slices()
            d.check_flows()
            self.assertEqual(d.kind_events, info['slices'])
        print(f'\ns105: {rep["segments"]} files, MB {[round(s / 1e6) for s in sizes]}, total {sum(sizes) / 1e6:.0f} MB, '
              f'{rep["slices_written"]} slices, wall {wall:.1f} s (export {rep["wall_seconds"]} s), '
              f'peak RSS {rep["peak_rss_mb"]} MB, {rep["tracks"]} tracks')
        print('  flow match:', json.dumps(rep['flow_stats']))


class WholeSessionEvents(unittest.TestCase):
    def test_whole_session_keeps_events_before_and_after_the_windows(self):
        root = scratch('trace-whole-events')
        synthetic_store(os.path.join(root, 'store'))
        names, rep = export(root, os.path.join(root, 'out'))
        d = Decoded(os.path.join(root, 'out', names[0]))
        # the lap event 50 s before the first window is inside the whole-session export
        self.assertEqual(rep['events_kept'], 3)
        self.assertEqual(rep['events_total'], 3)
        kinds = sorted(d.desc[u]['name'] for u in d.children(d.named('events (events.tsv)')[0]))
        self.assertEqual(kinds, ['journal', 'kernel', 'lap'])



if __name__ == '__main__':
    unittest.main()
