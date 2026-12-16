#!/usr/bin/env python3
"""pfview decode/assembly tests. Run on kvmhost only (needs cc, the collector runs
and the pf kind headers under /root/pfview):

    rsync -a ~/lkl-freebsd/ps5/pf/ kvmhost:/root/pfview/src/pf/
    rsync -a ~/lkl-freebsd/tests/pfview_decode.py kvmhost:/root/pfview/src/tests/
    ssh kvmhost 'cd /root/pfview/src/tests && python3 pfview_decode.py'          # unit + real data
    ssh kvmhost 'cd /root/pfview/src/tests && python3 pfview_decode.py bench'    # throughput

Environment: PFVIEW_SKIP_REAL=1 skips the collector-run tests.
"""
import base64
import heapq
import mmap
import os
import random
import re
import sys
import time
import unittest
from array import array
from collections import Counter, defaultdict
from contextlib import contextmanager
from pathlib import Path

HERE = Path(__file__).resolve().parent
for cand in (HERE.parent / 'pf', HERE.parent / 'ps5' / 'pf'):
    if (cand / 'pf_analyze.py').exists():
        sys.path.insert(0, str(cand))
        break

import pf_analyze as pa  # noqa: E402
from pfview import native, records  # noqa: E402

RUNS = Path('/root/.local/state/sottr/runs')
MAIN_RUN = RUNS / 'collect-pf95b-20261214T222032Z'
KINDS_DIRS = (Path('/root/pfview/kinds/kernel'), Path('/root/pfview/kinds/frontend'))
SKIP_REAL = bool(os.environ.get('PFVIEW_SKIP_REAL')) or not (MAIN_RUN / 'logs-9530.log').exists() \
    or not KINDS_DIRS[0].exists()

PFB = re.compile(rb'pfb (core|gpud|comp) w=(\d+) n=(\d+) (?:(abs) )?([A-Za-z0-9+/=]+)\s*$')
WIN = re.compile(rb'pf (core|gpud|comp) win w=(\d+) .*? base=(\d+) ')


@contextmanager
def no_native():
    """Force every native entry point onto its Python twin."""
    saved = native.load
    native.load = lambda: None
    try:
        yield
    finally:
        native.load = saved


def load_kinds():
    return pa.read_kinds(*KINDS_DIRS)


def reference_rows(layer, n, payload, base, absolute):
    """decode_packed -> tuples (t, end, kind, tid, a, b, c), kinds as numbers."""
    recs = pa.decode_packed(layer, 0, n, payload, base, native._IntKinds, absolute)
    return [(r.t, r.end, r.kind, r.tid, r.a, r.b, r.c) for r in recs]


def decode_native(chunks):
    """chunks: [(n, absolute, payload bytes, base)] -> (cols, status)."""
    blob = b''.join(c[2] for c in chunks)
    meta = array('Q')
    off = 0
    for n, absolute, payload, base in chunks:
        meta.extend((off, len(payload), n, 1 if absolute else 0, 0 if absolute else base))
        off += len(payload)
    return native.decode_chunks(blob, meta, len(chunks), sum(c[0] for c in chunks))


def rows_of(cols):
    return list(zip(*cols))


# ------------------------------------------------------------ synthetic data --

def varint(v):
    out = bytearray()
    while True:
        b = v & 0x7f
        v >>= 7
        if v:
            out.append(b | 0x80)
        else:
            out.append(b)
            return bytes(out)


def encode_chunk(recs, base, absolute):
    """recs: (t, dur, kind, tid, a, b, c) -> base64 payload."""
    out = bytearray()
    last = base
    for t, dur, kind, tid, a, b, c in recs:
        out += varint(t if absolute else t - last)
        last = t
        for v in (dur, kind, tid, a, b, c):
            out += varint(v)
    return base64.b64encode(bytes(out))


def comm_words(name):
    raw = name.encode().ljust(16, b'\0')
    return int.from_bytes(raw[:8], 'little'), int.from_bytes(raw[8:16], 'little')


class Synth:
    """Builds log lines for synthetic windows on a consistent set of clocks:
    core host ns H, guest = H - 0.7 s, tsc = 1.6 * H, comp/gpud mono = H + 36 s."""
    GUEST_OFF = 700_000_000
    COMP_OFF = 36_000_000_000
    WIN_NS = 125_000_000

    def __init__(self, kinds):
        self.names, self.numbers = kinds
        self.num = {layer: {n: k for k, n in self.numbers[layer].items()} for layer in pa.LAYERS}
        self.stream = []     # (source, prefix, line)

    def host0(self, wid):
        return 100_000_000_000 + wid * 4_000_000_000

    def start_ms(self, wid):
        return (self.host0(wid) + self.COMP_OFF) // 1_000_000

    def header(self, layer, wid, recs, dropped=0, base=None, hist=None, sampled=4):
        h0 = self.host0(wid)
        t0 = h0 if layer == 'core' else h0 + self.COMP_OFF
        t1 = t0 + self.WIN_NS
        tsc0 = int(h0 * 1.6)
        tsc1 = tsc0 + int(self.WIN_NS * 1.6)
        base = t0 if base is None else base
        hist = f'1:{dropped}' if hist is None and dropped else (hist or '-')
        extra = ' sampler_overruns=0 stretched=0 stream=1 sampled=%d sampled_at=0 thinned=0' % sampled \
            if layer == 'core' else ' stream=1'
        return (f'pf {layer} win w={wid} t0={t0} t1={t1} tsc0={tsc0} tsc1={tsc1} base={base} '
                f'recs={recs} dropped={dropped} skipped=0{extra} drop={hist}')

    def clock(self, layer, wid):
        h1 = self.host0(wid) + self.WIN_NS + 1_000_000
        tsc = int(h1 * 1.6)
        if layer == 'core':
            return (f'pf core clock w={wid} host_ns={h1} tsc={tsc} guest_mono_ns={h1 - self.GUEST_OFF} '
                    f'guest_real_ns={1_800_000_000_000_000_000 + h1}')
        return f'pf {layer} clock w={wid} mono_ns={h1 + self.COMP_OFF} tsc={tsc}'

    def thr(self, wid, gtid, btid, tgid, comm):
        return f'pf core thr w={wid} gtid={gtid} btid={btid} tgid={tgid} comm={comm}'

    def chunk(self, layer, wid, recs, base, absolute):
        payload = encode_chunk(recs, base, absolute).decode()
        return f'pfb {layer} w={wid} n={len(recs)} {"abs " if absolute else ""}{payload}'

    def rec(self, layer, wid, i, kind, tid=1, a=0, b=0, c=0, dur=1000):
        h0 = self.host0(wid)
        t = h0 + (0 if layer == 'core' else self.COMP_OFF) + 1_000_000 * (i + 1)
        return (t, dur, self.num[layer][kind] if isinstance(kind, str) else kind, tid, a, b, c)

    def add(self, source, prefix, line):
        self.stream.append((prefix, len(self.stream), source, line))

    def feed(self, asm, until=None):
        for prefix, _, source, line in sorted(self.stream):
            if until is None or prefix <= until:
                asm.feed_line(source, prefix, line.encode())


def drain(asm):
    return list(asm.completed())


def by_win(items):
    return {item[0][1]: item for item in items if item[0] is not None}


def window_state(item, layer):
    return next(r for r in item[2] if r[1] == layer)


class DecodeIdentity(unittest.TestCase):
    """Native decode == pf_analyze.decode_packed, incl. the Python fallback."""

    @classmethod
    def setUpClass(cls):
        cls.rng = random.Random(20261215)

    def synth_chunks(self, count, absolute):
        out = []
        for i in range(count):
            n = self.rng.randint(1, 60)
            base = self.rng.randint(0, 1 << 40)
            t = base if not absolute else self.rng.randint(0, 1 << 40)
            recs = []
            for _ in range(n):
                t += self.rng.randint(0, 5_000_000)
                recs.append((t, self.rng.choice((0, 1, 777, 1 << 31, (1 << 63) + 5)),
                             self.rng.choice((0, 2, 0x302, 0x1300, 0xffff_ffff)),
                             self.rng.choice((0, 1, 4242, 0xffff_ffff)),
                             self.rng.getrandbits(self.rng.choice((1, 8, 32, 64))),
                             self.rng.getrandbits(self.rng.choice((1, 8, 32, 64))),
                             self.rng.getrandbits(64)))
            recs = [r for r in recs if r[0] + r[1] <= pa.U64]
            if not recs:
                continue
            out.append((len(recs), absolute, encode_chunk(recs, base, absolute), base))
        return out

    def compare(self, chunks):
        cols, status = decode_native(chunks)
        i = 0
        good = bad = 0
        for (n, absolute, payload, base), st in zip(chunks, status):
            try:
                ref = reference_rows('x', n, payload.decode(), base, absolute)
            except ValueError:
                self.assertNotEqual(st, 0, 'decode_packed raised but native accepted')
                bad += 1
                continue
            self.assertEqual(st, 0, 'native rejected a chunk decode_packed accepts')
            got = rows_of(tuple(col[i:i + n] for col in cols))
            self.assertEqual(got, ref)
            i += n
            good += 1
        self.assertEqual(i, len(cols[0]))
        return good, bad

    def test_synthetic_extremes(self):
        for absolute in (False, True):
            good, bad = self.compare(self.synth_chunks(400, absolute))
            self.assertEqual(bad, 0)
            self.assertGreater(good, 300)

    def test_invalid_chunks_match(self):
        chunks = self.synth_chunks(300, False) + self.synth_chunks(300, True)
        mutated = []
        for n, absolute, payload, base in chunks:
            kind = self.rng.randrange(8)
            p = bytearray(payload)
            if kind == 0:
                p[self.rng.randrange(len(p))] = ord('!')
            elif kind == 1:
                p = p[:-self.rng.randint(1, 3)]
            elif kind == 2:
                p += b'=' * self.rng.randint(1, 2)
            elif kind == 3:
                n += self.rng.choice((-1, 1, 5))
            elif kind == 4:
                p = p[:len(p) // 2 // 4 * 4]
            elif kind == 5:
                p[self.rng.randrange(len(p))] = ord('=')
            elif kind == 6:
                p += b'AAAA'
            if n <= 0:
                n = 1
            mutated.append((n, absolute, bytes(p), base))
        good, bad = self.compare(mutated)
        self.assertGreater(bad, 50)
        self.assertGreater(good, 20)

    def test_varint_edges(self):
        # 10-byte varints: 2^64-1 ok, 2^64 overflow, unterminated, truncated.
        def chunk(raw, n=1):
            return (n, True, base64.b64encode(raw), 0)
        ok = varint(0) + varint(0) + varint(1) + varint(1) + varint((1 << 64) - 1) + varint(0) + varint(0)
        over = varint(0) + varint(0) + varint(1) + varint(1) + (varint(1 << 64)) + varint(0) + varint(0)
        unterminated = bytes([0x80] * 11)
        trunc = ok[:-1]
        trailing = ok + b'\0'
        self.compare([chunk(ok), chunk(over), chunk(unterminated + ok), chunk(trunc), chunk(trailing)])

    def test_fallback_matches_native(self):
        if not native.available():
            self.skipTest('no cc: native path unavailable')
        chunks = self.synth_chunks(80, False) + self.synth_chunks(80, True)
        cols_n, st_n = decode_native(chunks)
        with no_native():
            cols_p, st_p = decode_native(chunks)
        self.assertEqual([list(c) for c in cols_n], [list(c) for c in cols_p])
        self.assertEqual([bool(s) for s in st_n], [bool(s) for s in st_p])

    def test_real_s6837_every_chunk(self):
        if SKIP_REAL:
            self.skipTest('no collector run')
        mm, lo, hi = session_slice(MAIN_RUN / 'logs-9530.log', 6837)
        bases = {}
        chunks = []
        for line in mm[lo:hi].split(b'\n'):
            m = WIN.search(line)
            if m:
                bases[m[1].decode(), int(m[2])] = int(m[3])
                continue
            m = PFB.search(line)
            if m:
                chunks.append((m[1].decode(), int(m[2]), int(m[3]), m[4] is not None, m[5]))
        self.assertGreater(len(chunks), 10_000)
        # headerless windows decode against a fixed odd base: still must match
        todo = [(n, ab, p, bases.get((layer, w), 123_456_789_012)) for layer, w, n, ab, p in chunks]
        good, bad = self.compare(todo)
        self.assertEqual(bad, 0)
        self.assertEqual(sum(c[0] for c in todo), 963706)

    def test_real_s110_sample(self):
        if SKIP_REAL:
            self.skipTest('no collector run')
        mm, lo, hi = session_slice(MAIN_RUN / 'logs-9530.log', 110)
        bases = {}
        chunks = defaultdict(list)
        for line in mm[lo:hi].split(b'\n'):
            m = WIN.search(line)
            if m:
                bases[m[1].decode(), int(m[2])] = int(m[3])
                continue
            m = PFB.search(line)
            if m and int(m[2]) % 5 == 0:
                chunks[m[1].decode(), int(m[2])].append((int(m[3]), m[4] is not None, m[5]))
        todo = []
        for (layer, w), cl in chunks.items():
            base = bases.get((layer, w))
            if base is None:
                continue
            todo += [(n, ab, p, base) for n, ab, p in cl]
        self.assertGreater(sum(1 for t in todo if not t[1]), 1000, 'sample needs relative chunks')
        self.assertGreater(sum(1 for t in todo if t[1]), 1000, 'sample needs absolute chunks')
        good, bad = self.compare(todo)
        self.assertEqual(bad, 0)


class ClockStages(unittest.TestCase):
    def test_chain_matches_clock_transform(self):
        rng = random.Random(7)
        pairs, cpairs = [], []
        host = 50_000_000_000
        for _ in range(40):
            host += rng.randint(3_000_000_000, 5_000_000_000)
            tsc = int(host * 1.6) + rng.randint(-5000, 5000)
            pairs.append(dict(host_ns=host, tsc=tsc, guest_mono_ns=host - 36_000_000_000 + rng.randint(-1000, 1000)))
            cpairs.append(dict(mono_ns=host + 36_000_000_000 + rng.randint(-3000, 3000), tsc=tsc + rng.randint(0, 1 << 20)))
        # include a non-monotonic and a zero entry: clock_transform drops them
        pairs.insert(5, dict(host_ns=pairs[5]['host_ns'] + 1, tsc=1, guest_mono_ns=0))
        model = records.ClockModel()
        model.set_rate('core', 199_537_500, 125_000_000)
        model.set_rate('comp', 199_537_500, 125_000_000)
        for p in pairs:
            model.add_core(p['host_ns'], p['tsc'], p['guest_mono_ns'], 0)
        for p in cpairs:
            model.add_layer('comp', p['mono_ns'], p['tsc'])
        ref_h2g = pa.clock_transform(pairs, 'host_ns', 'guest_mono_ns', 1, 1)
        ref_t2h = pa.clock_transform(pairs, 'tsc', 'host_ns', 125_000_000, 199_537_500)
        ref_m2t = pa.clock_transform(cpairs, 'mono_ns', 'tsc', 199_537_500, 125_000_000)
        values = [rng.randint(0, 400_000_000_000) for _ in range(3000)] + [0, 1, pairs[0]['host_ns'] - 5, 10 ** 12]
        for chain_layer, ref in (('core', ref_h2g), ('comp', lambda v: ref_h2g(ref_t2h(ref_m2t(v))))):
            chain = model.chain(chain_layer)
            expect = [ref(v) for v in values]
            native_vals = array('q', values)
            native.convert(native_vals, chain)
            self.assertEqual(list(native_vals), expect, chain_layer)
            with no_native():
                py_vals = array('q', values)
                native.convert(py_vals, chain)
            self.assertEqual(list(py_vals), expect, chain_layer + ' fallback')

    def test_incremental_equals_batch_out_of_order(self):
        rng = random.Random(3)
        pairs = [(1_000 * i + rng.randint(0, 900), 2_000 * i + rng.randint(0, 1900)) for i in range(1, 200)]
        shuffled = pairs[:]
        rng.shuffle(shuffled)
        stage = records.ClockStage(1, 1)
        for s, t in shuffled:
            stage.add(s, t)
        ref = pa.clock_transform([dict(a=s, b=t) for s, t in pairs], 'a', 'b', 1, 1)
        for v in (0, 5, 77_777, 150_000, 500_000):
            self.assertEqual(stage(v), ref(v))

    def test_payload_conversion_matches_normalize_record(self):
        names, numbers = load_kinds() if not SKIP_REAL else (None, None)
        if names is None:
            self.skipTest('needs kind headers')
        model = records.ClockModel()
        model.set_rate('core', 199_537_500, 125_000_000)
        model.set_rate('comp', 199_537_500, 125_000_000)
        host = 10_000_000_000
        for i in range(10):
            host += 4_000_000_000
            model.add_core(host, int(host * 1.6), host - 700_000_000, 0)
            model.add_layer('gpud', host + 36_000_000_000, int(host * 1.6) + 3)
        chain = model.chain('gpud')
        flags = records.payload_flags((names, numbers))['gpud']
        by_name = {n: k for k, n in numbers['gpud'].items()}
        rng = random.Random(11)
        rows = []
        for _ in range(400):
            kind = rng.choice(['GPUD_LOCK', 'GPUD_VTEST_READ', 'RADV_GPU_LATE', 'RADV_KICK',
                               'RADV_CALIBRATE', 'HCPU_TICKS', 'GPUD_LOCK_SUMMARY'])
            if kind not in by_name:
                continue
            t = 46_000_000_000 + rng.randint(0, 30_000_000_000)
            word = lambda: rng.choice((0, pa.U64, 46_000_000_000 + rng.randint(0, 3 * 10 ** 10)))
            if kind == 'HCPU_TICKS':
                word = lambda: rng.getrandbits(32) % 5_000_000 | (rng.getrandbits(32) % 5_000_000) << 32
            rows.append((kind, t, t + rng.randint(0, 10 ** 6), word(), word(), word()))
        kind_arr = array('I', (by_name[r[0]] for r in rows))
        t0 = array('q', (r[1] for r in rows))
        t = array('q', t0)
        end = array('q', (r[2] for r in rows))
        a, b, c = (array('Q', (r[i] for r in rows)) for i in (3, 4, 5))
        convert = lambda v: native.chain_value(chain, v)
        want = []
        for r in rows:
            rec = pa.Record('gpud', r[0], 0, r[1], r[2], 1, r[3], r[4], r[5])
            norm = pa.normalize_record(rec, convert)
            want.append((norm.t, norm.end, norm.a, norm.b, norm.c))
        for mode in ('native', 'python'):
            tt, ee, aa, bb, cc = array('q', t0), array('q', end), array('Q', a), array('Q', b), array('Q', c)
            ctx = no_native() if mode == 'python' else contextmanager(lambda: (yield))()
            with ctx:
                native.convert(tt, chain)
                native.convert(ee, chain)
                native.payload(kind_arr, t0, tt, aa, bb, cc, flags, chain)
            got = []
            for i in range(len(rows)):
                got.append((tt[i], ee[i], aa[i], bb[i], cc[i]))
            for i, (g, w) in enumerate(zip(got, want)):
                if rows[i][0] == 'HCPU_TICKS':
                    # pf_analyze lets a negative delta leak into the other word; we keep 32-bit words.
                    for gv, wv in zip(g[2:], w[2:]):
                        if wv >= 0:
                            self.assertEqual(gv, wv, (mode, rows[i]))
                    self.assertEqual(g[:2], w[:2])
                else:
                    self.assertEqual(g, w, (mode, rows[i]))


class SortGather(unittest.TestCase):
    def test_stable_argsort_both_paths(self):
        rng = random.Random(5)
        n = 5000
        t = array('q', (rng.choice((0, 1, 2, 10 ** 12, -5)) + i // 3 for i in range(n)))
        d = array('q', (rng.randint(0, 3) for _ in range(n)))
        want = sorted(range(n), key=lambda i: (t[i], d[i]))
        idx = native.argsort(t, d)
        self.assertEqual(list(idx), want)
        with no_native():
            self.assertEqual(list(native.argsort(t, d)), want)
        ordered = array('q', sorted(t))
        zero = array('q', [0]) * n
        self.assertIsNone(native.argsort(ordered, zero))
        col = array('Q', (rng.getrandbits(64) for _ in range(n)))
        self.assertEqual(list(native.gather(col, idx)), [col[i] for i in want])


# ------------------------------------------------------- window assembly -----

class WindowStates(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        if not KINDS_DIRS[0].exists():
            raise unittest.SkipTest('kind headers not available')
        cls.kinds = load_kinds()

    def asm(self):
        return records.WindowAssembler(self.kinds, records.ClockModel(), boot=3)

    def add_window(self, s, wid, counts, *, header_layers=('core', 'gpud', 'comp'), lap=None,
                   core_relative=False, drop=0, clocks=True, mirror_header=()):
        """counts: {layer: (declared, delivered)}; chunks carry `delivered` rows."""
        start = s.start_ms(wid)
        for layer in pa.LAYERS:
            if layer not in counts:
                continue
            declared, delivered = counts[layer]
            recs = [s.rec(layer, wid, i, 'THR_CPU' if layer == 'core' else 'COMP_FRAME_EVENT', tid=100 + i % 5, a=257)
                    for i in range(delivered)]
            h0 = s.host0(wid)
            base = (h0 if layer == 'core' else h0 + s.COMP_OFF) + (123 if layer == 'core' else 0)
            relative = core_relative and layer == 'core'
            for k in range(0, len(recs), 4):
                part = recs[k:k + 4]
                b = base if relative else 0
                s.add('main', start + 10 + k, s.chunk(layer, wid, part, b, not relative))
            when = start + (1700 if layer == 'core' else 250)
            hdr = s.header(layer, wid, declared, dropped=drop, base=base)
            if layer in header_layers:
                s.add('main', when, hdr)
            if layer in mirror_header:
                s.add('mirror', when + 20, hdr)
            if clocks:
                s.add('main', when + 1, s.clock(layer, wid))
        if lap is not None:
            s.add('main', start + lap, 'ps5wl-compositor: ps5log: client lapped, lost 12 lines')

    def test_complete_partial_lap_unexplained_live(self):
        s = Synth(self.kinds)
        self.add_window(s, 100, {l: (9, 9) for l in pa.LAYERS})                         # complete
        self.add_window(s, 101, {'core': (9, 9), 'gpud': (9, 5), 'comp': (9, 9)}, lap=1000)  # lap in range
        self.add_window(s, 102, {'core': (9, 9), 'gpud': (9, 9), 'comp': (9, 6)}, lap=3700)  # lap too late
        self.add_window(s, 103, {'core': (9, 9), 'gpud': (9, 9), 'comp': (9, 9)})
        # trailing window: stream ends before its deadline
        self.add_window(s, 104, {'core': (9, 9), 'gpud': (9, 3), 'comp': (9, 9)})
        # push the clock far beyond windows 100-103 deadlines but not window 104's
        s.add('main', s.start_ms(104) + 3000, 'ps5wl-compositor: something unrelated')
        asm = self.asm()
        s.feed(asm)
        asm.flush(session_end=s.start_ms(104) + 3000)
        items = by_win(drain(asm))
        self.assertEqual(sorted(items), [100, 101, 102, 103, 104])
        states = {(w, r[1]): r[12] for w, it in items.items() for r in it[2]}
        for layer in pa.LAYERS:
            self.assertEqual(states[100, layer], 'complete')
            self.assertEqual(states[103, layer], 'complete')
        self.assertEqual(states[101, 'gpud'], 'partial-lap')
        self.assertEqual(states[101, 'core'], 'complete')       # received == recs is checked first
        self.assertEqual(states[102, 'comp'], 'partial-unexplained')
        self.assertEqual(states[104, 'gpud'], 'partial-live')
        row = window_state(items[101], 'gpud')
        self.assertEqual((row[4], row[5]), (9, 5))               # declared, received
        self.assertEqual(items[101][0], (3, 101))
        self.assertEqual(asm.stats['lap_notices'], 2)
        self.assertEqual(asm.stats['lost_lines'], 24)

    def test_relative_chunks_wait_for_mirror_header(self):
        s = Synth(self.kinds)
        # header only in the mirror, 1.7 s late; chunks relative to base
        self.add_window(s, 110, {l: (8, 8) for l in pa.LAYERS}, core_relative=True,
                        header_layers=('gpud', 'comp'), mirror_header=('core',))
        self.add_window(s, 111, {l: (8, 8) for l in pa.LAYERS}, core_relative=True)
        asm = self.asm()
        s.feed(asm)
        asm.flush()
        items = by_win(drain(asm))
        core = window_state(items[110], 'core')
        self.assertEqual((core[4], core[5], core[12]), (8, 8, 'complete'))
        layer = items[110][1]['layer']
        core_t = [t for t, l in zip(items[110][1]['t'], layer) if l == 0]
        h0 = s.host0(110)
        self.assertEqual(core_t, [h0 + 1_000_000 * (i + 1) - Synth.GUEST_OFF for i in range(8)])

    def test_headerless_orphans(self):
        s = Synth(self.kinds)
        self.add_window(s, 120, {l: (8, 8) for l in pa.LAYERS}, core_relative=True,
                        header_layers=('gpud', 'comp'))
        self.add_window(s, 121, {l: (8, 8) for l in pa.LAYERS}, header_layers=('gpud', 'comp'))  # absolute
        self.add_window(s, 130, {l: (8, 8) for l in pa.LAYERS})
        s.add('main', s.start_ms(130) + 20_000, 'unrelated')
        asm = self.asm()
        s.feed(asm)
        asm.flush()
        items = by_win(drain(asm))
        rel = window_state(items[120], 'core')
        self.assertEqual((rel[4], rel[5], rel[7], rel[12]), (-1, 0, 8, 'partial-unexplained'))
        absolute = window_state(items[121], 'core')
        self.assertEqual((absolute[4], absolute[5], absolute[7], absolute[12]), (-1, 8, 8, 'partial-unexplained'))

    def test_sparse_clock_anchors_equal_full_interpolation(self):
        s = Synth(self.kinds)
        wids = list(range(140, 160))
        for wid in wids:
            self.add_window(s, wid, {l: (6, 6) for l in pa.LAYERS}, clocks=(wid % 3 == 0))
        asm = self.asm()
        s.feed(asm)
        asm.flush()
        items = by_win(drain(asm))
        self.assertEqual(sorted(items), wids)
        # reference: batch clock_transform over the same anchors
        core_pairs, comp_pairs = [], []
        for wid in wids:
            if wid % 3:
                continue
            h1 = s.host0(wid) + Synth.WIN_NS + 1_000_000
            tsc = int(h1 * 1.6)
            core_pairs.append(dict(host_ns=h1, tsc=tsc, guest_mono_ns=h1 - Synth.GUEST_OFF))
            comp_pairs.append(dict(mono_ns=h1 + Synth.COMP_OFF, tsc=tsc))
        cycles, ns = int(Synth.WIN_NS * 1.6), Synth.WIN_NS
        h2g = pa.clock_transform(core_pairs, 'host_ns', 'guest_mono_ns', 1, 1)
        t2h = pa.clock_transform(core_pairs, 'tsc', 'host_ns', ns, cycles)
        m2t = pa.clock_transform(comp_pairs, 'mono_ns', 'tsc', cycles, ns)
        for wid in wids:
            rows = items[wid][1]
            for t, dur, layer in zip(rows['t'], rows['dur'], rows['layer']):
                i = None
            for k in range(len(rows['t'])):
                layer = rows['layer'][k]
                raw_t = s.rec(pa.LAYERS[layer], wid, 0, 'THR_CPU')[0]
            # recompute the expected times per layer in row order
            got = defaultdict(list)
            for k in range(len(rows['t'])):
                got[rows['layer'][k]].append((rows['t'][k], rows['dur'][k]))
            for layer in (0, 1, 2):
                raw = [s.rec(pa.LAYERS[layer], wid, i, 'THR_CPU')[0] for i in range(6)]
                if layer == 0:
                    expect = [(h2g(t), h2g(t + 1000) - h2g(t)) for t in raw]
                else:
                    expect = [(h2g(t2h(m2t(t))), h2g(t2h(m2t(t + 1000))) - h2g(t2h(m2t(t)))) for t in raw]
                self.assertEqual(got[layer], expect, (wid, layer))
        self.assertEqual(len(asm.clock.anchors), len(core_pairs))
        self.assertEqual(asm.clock.tsc_hz, 1_600_000_000)

    def test_memory_bounded_streaming(self):
        s = Synth(self.kinds)
        asm = self.asm()
        peak = 0
        emitted = 0
        for wid in range(200, 330):
            self.add_window(s, wid, {l: (6, 6) for l in pa.LAYERS})
        for prefix, _, source, line in sorted(s.stream):
            asm.feed_line(source, prefix, line.encode())
            if len(asm.open) > peak:
                peak = len(asm.open)
            for _ in asm.completed():
                emitted += 1
        self.assertLessEqual(peak, 6)
        asm.flush()
        emitted += sum(1 for it in asm.completed() if it[0] is not None)
        self.assertEqual(emitted, 130)


class IdentityRules(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        if not KINDS_DIRS[0].exists():
            raise unittest.SkipTest('kind headers not available')
        cls.kinds = load_kinds()

    def run_scenario(self, build):
        s = Synth(self.kinds)
        build(s)
        asm = records.WindowAssembler(self.kinds, records.ClockModel())
        s.feed(asm)
        asm.flush()
        items = drain(asm)
        return asm, by_win(items), items

    def window(self, s, wid, core_recs, thr=(), extra_chunks=()):
        start = s.start_ms(wid)
        recs = list(core_recs)
        for k in range(0, len(recs), 5):
            s.add('main', start + 10 + k, s.chunk('core', wid, recs[k:k + 5], 0, True))
        for layer in ('gpud', 'comp'):
            s.add('main', start + 250, s.header(layer, wid, 0))
            s.add('main', start + 251, s.clock(layer, wid))
        s.add('main', start + 1700, s.header('core', wid, len(recs)))
        s.add('main', start + 1701, s.clock('core', wid))
        for line in thr:
            s.add('main', start + 1702, line)

    def rows_by(self, item, kind_number, tid=None):
        r = item[1]
        return [(r['tid'][i], r['tgid'][i], r['comm'][i], r['ident'][i]) for i in range(len(r['t']))
                if r['kind'][i] == kind_number and (tid is None or r['tid'][i] == tid)]

    def test_identity_rules(self):
        def build(s):
            n = s.num['core']
            # windows 200, 201, 202; thread 5 'A' seen in 200 and 202 only (carried into 201 only
            # when both neighbours agree); thread 6 'B' only in 201; thread 9 'D' changes comm
            # between 200 and 202 (no carry).
            thr200 = [s.thr(200, 5, 50, 5, 'A'), s.thr(200, 9, 90, 9, 'D'), s.thr(200, 7, 70, 7, 'T7'),
                      s.thr(200, 8, 70, 8, 'T8')]
            thr202 = [s.thr(202, 5, 50, 5, 'A'), s.thr(202, 9, 90, 9, 'D2')]
            thr201 = [s.thr(201, 6, 60, 6, 'B'), s.thr(201, 7, 70, 7, 'T7'), s.thr(201, 8, 70, 8, 'T8')]
            wide = lambda wid: [
                s.rec('core', wid, 0, 'SYS_CALL', tid=5),
                s.rec('core', wid, 1, 'SYS_CALL', tid=6),
                s.rec('core', wid, 2, 'SYS_CALL', tid=9),
                s.rec('core', wid, 3, 'SYS_CALL', tid=999),
                s.rec('core', wid, 4, 'SYS_CALL', tid=0),
                s.rec('core', wid, 5, 'THR_CPU', tid=70, a=256),          # btid 70 -> guest 7 and 8
                s.rec('core', wid, 6, 'NET_EXEC', tid=70),                # not attributable
                s.rec('core', wid, 7, 'VMA', tid=5),                      # guest TGID 5
                s.rec('core', wid, 8, 'THR_CPU', tid=91, a=257),          # role: core-gpu-worker
                s.rec('core', wid, 9, 'GPU_WORKER', tid=91),
                s.rec('core', wid, 10, 'THR_CPU', tid=60, a=256),         # btid 60
                s.rec('core', wid, 11, 'WAKE_STUCK', tid=5),
            ]
            r201 = wide(201) + [s.rec('core', 201, 12, 'THR', tid=11, a=(110 << 32) | 11,
                                      b=comm_words('xyz')[0], c=comm_words('xyz')[1]),
                                s.rec('core', 201, 13, 'SYS_CALL', tid=11)]
            self.window(s, 200, wide(200), thr200)
            self.window(s, 201, r201, thr201)
            self.window(s, 202, wide(202), thr202)

        asm, items, _ = self.run_scenario(build)
        kn = {name: k for k, name in self.kinds[1]['core'].items()}
        cidx = asm.comm_index
        # window 200: thread 5 exact via thr line
        row = self.rows_by(items[200], kn['SYS_CALL'], 5)[0]
        self.assertEqual((row[1], row[2], row[3]), (5, cidx('A'), 0))
        # window 201: thread 5 carried (both neighbours agree) -> inferred
        row = self.rows_by(items[201], kn['SYS_CALL'], 5)[0]
        self.assertEqual((row[1], row[2], row[3]), (5, cidx('A'), 1))
        # thread 6 observed in 201 exact; absent in 200/202 (no carry the other way)
        self.assertEqual(self.rows_by(items[201], kn['SYS_CALL'], 6)[0][3], 0)
        self.assertEqual(self.rows_by(items[200], kn['SYS_CALL'], 6)[0][3], records.native.IDENT_UNRESOLVED)
        # thread 9 changes comm between neighbours: not carried into 201 -> unresolved
        self.assertEqual(self.rows_by(items[201], kn['SYS_CALL'], 9)[0][3], records.native.IDENT_UNRESOLVED)
        self.assertEqual(self.rows_by(items[200], kn['SYS_CALL'], 9)[0][3], 0)
        # unknown tid -> unresolved; tid 0 -> not thread attributable
        self.assertEqual(self.rows_by(items[200], kn['SYS_CALL'], 999)[0][3], 4)
        self.assertEqual(self.rows_by(items[200], kn['SYS_CALL'], 0)[0][3], 3)
        # btid 70 maps to guest threads 7 and 8 -> ambiguous
        self.assertEqual(self.rows_by(items[200], kn['THR_CPU'], 70)[0][3], 2)
        # btid 60 maps to exactly guest thread 6 (window 201)
        row = self.rows_by(items[201], kn['THR_CPU'], 60)[0]
        self.assertEqual((row[1], row[2], row[3]), (6, cidx('B'), 0))
        # socket-keyed kind: not thread attributable whatever the tid
        row = self.rows_by(items[200], kn['NET_EXEC'])[0]
        self.assertEqual((row[1], row[2], row[3]), (0, 0, 3))
        # VMA tid is a TGID
        row = self.rows_by(items[200], kn['VMA'])[0]
        self.assertEqual((row[0], row[1], row[3]), (5, 5, 0))
        # native role threads: THR_CPU role 257 names btid 91; GPU_WORKER resolves through it
        for kind in ('THR_CPU', 'GPU_WORKER'):
            row = self.rows_by(items[200], kn[kind], 91)[0]
            self.assertEqual((row[1], row[2], row[3]), (0, cidx('core-gpu-worker'), 0), kind)
        # guest-or-BSD kind: tid 5 is a guest tid and not a btid here -> plain guest match
        self.assertEqual(self.rows_by(items[200], kn['WAKE_STUCK'], 5)[0][3], 0)
        # THR record in 201 identifies tid 11 and shows up in identity rows
        row = self.rows_by(items[201], kn['SYS_CALL'], 11)[0]
        self.assertEqual((row[1], row[2], row[3]), (11, cidx('xyz'), 0))

    def test_identity_intervals(self):
        def build(s):
            for wid in (300, 301, 302, 304):
                thr = [s.thr(wid, 5, 50, 5, 'A')]
                if wid == 301:
                    thr = []              # absent in 301; carried because 300 and 302 agree
                self.window(s, wid, [s.rec('core', wid, 0, 'SYS_CALL', tid=5)], thr)

        asm, items, all_items = self.run_scenario(build)
        rows = [r for item in all_items for r in item[3]]
        a = [r for r in rows if r[3] == 'A']
        by_source = {(r[4], r[5], r[6]) for r in a}
        # observed 300, carried 301, observed 302; 304 is a separate interval (303 missing)
        self.assertEqual(by_source, {(300, 300, 'line'), (301, 301, 'carried'),
                                     (302, 302, 'line'), (304, 304, 'line')})
        self.assertEqual(self.rows_by(items[301], {n: k for k, n in self.kinds[1]['core'].items()}['SYS_CALL'])[0][3], 1)
        self.assertTrue(all(r[0] == 50 and r[1] == 5 and r[2] == 5 for r in a))

    @staticmethod
    def thrb(wid, base, entries, per_line=2):
        """`pf core thrb` lines; base None = full. entries: (delete, gtid, btid, tgid, comm str)."""
        blobs = []
        for k in range(0, max(len(entries), 1), per_line):
            data = b''
            for delete, g, b, t, comm in entries[k:k + per_line]:
                raw = b'' if delete else comm.encode()
                data += varint(g << 1 | delete) + varint(b) + varint(t) + varint(len(raw)) + raw
            blobs.append(base64.b64encode(data).decode() if data else '-')
        how = 'full=1' if base is None else f'base={base}'
        return [f'pf core thrb w={wid} {how} p={i}/{len(blobs)} {p}' for i, p in enumerate(blobs, 1)]

    def test_packed_thr_equals_text(self):
        tables = {200: {5: ('A', 50, 5), 9: ('D', 90, 9), 7: ('T7', 70, 7), 8: ('T8', 70, 8)},
                  201: {6: ('B', 60, 6), 7: ('T7', 70, 7), 8: ('T8', 70, 8)},
                  202: {5: ('A', 50, 5), 9: ('D2', 90, 9)}}
        recs = lambda s, wid: [s.rec('core', wid, i, 'SYS_CALL', tid=t) for i, t in enumerate((5, 6, 7, 9, 999))]

        def run(packed):
            def build(s):
                prev = {}
                for wid, table in tables.items():
                    if packed:
                        ent = [(1, g, prev[g][1], prev[g][2], '') for g in prev if g not in table]
                        ent += [(0, g, b, t, c) for g, (c, b, t) in table.items() if prev.get(g) != (c, b, t)]
                        lines = self.thrb(wid, None if wid == 200 else wid - 1, ent)
                        if wid == 202:           # a mirror copy of the same lines is harmless
                            lines = lines + lines
                    else:
                        lines = [s.thr(wid, g, b, t, c) for g, (c, b, t) in table.items()]
                    prev = table
                    self.window(s, wid, recs(s, wid), lines)
            asm, items, allv = self.run_scenario(build)
            cols = {w: [(items[w][1]['tid'][i], asm.strings[items[w][1]['comm'][i]],
                         items[w][1]['tgid'][i], items[w][1]['ident'][i])
                        for i in range(len(items[w][1]['t']))] for w in tables}
            ids = sorted(r for item in allv for r in item[3])
            return cols, ids, asm.stats

        want = run(False)
        got = run(True)
        self.assertEqual(got[:2], want[:2])
        self.assertFalse([k for k in got[2] if 'thr' in k and 'invalid' in k or 'delta' in k])

    def test_packed_thr_gap_is_counted(self):
        def build(s):
            self.window(s, 200, [s.rec('core', 200, 0, 'SYS_CALL', tid=5)],
                        self.thrb(200, None, [(0, 5, 50, 5, 'A')]))
            # window 201's lines never arrive; 202 patches 201
            self.window(s, 202, [s.rec('core', 202, 0, 'SYS_CALL', tid=5)],
                        self.thrb(202, 201, [(0, 6, 60, 6, 'B')]))
        asm, items, _ = self.run_scenario(build)
        self.assertEqual(asm.stats['thrb delta without base'], 1)

    def test_native_ident_equals_python(self):
        if not native.available():
            self.skipTest('no cc')
        rng = random.Random(9)
        g = native.IdMap([(k, k % 7, k % 5, k % 3) for k in rng.sample(range(1, 400), 150)])
        b = native.IdMap([(k, k % 11, k % 13, (k + 1) % 3) for k in rng.sample(range(1, 400), 150)])
        n = 4000
        tid = array('I', (rng.randint(0, 420) for _ in range(n)))
        kind = array('I', (rng.randint(0, 20) for _ in range(n)))
        kmode = array('B', (rng.randint(0, 4) for _ in range(32)))
        want = native.identify(tid, kind, kmode, g, b)
        with no_native():
            got = native.identify(tid, kind, kmode, g, b)
        self.assertEqual([list(x) for x in want], [list(x) for x in got])


# ----------------------------------------------------------- real collector --

def session_slice(path, pid, nth=0):
    """(mmap, lo, hi): byte range of the nth `compositor entry pid=<pid>` session
    in a collector log up to the next compositor entry."""
    with open(path, 'rb') as f:
        mm = mmap.mmap(f.fileno(), 0, access=mmap.ACCESS_READ)
    needle = b'compositor entry pid=%d uid' % pid
    pos = -1
    for _ in range(nth + 1):
        pos = mm.find(needle, pos + 1)
        assert pos >= 0, f'no session pid={pid}'
    lo = mm.rfind(b'\n', 0, pos) + 1
    nxt = mm.find(b'compositor entry pid=', pos + len(needle))
    hi = len(mm) if nxt < 0 else mm.rfind(b'\n', 0, nxt) + 1
    return mm, lo, hi


def prefix_of(line):
    if line.startswith(b'['):
        end = line.find(b' ms]', 1, 24)
        if end > 0:
            try:
                return int(line[1:end])
            except ValueError:
                return None
    return None


def main_stream(mm, lo, hi):
    """(prefix, 0, 'main', line) for pf/lap lines of the slice."""
    last = 0
    for line in mm[lo:hi].split(b'\n'):
        p = prefix_of(line)
        if p is not None:
            last = p
        if b' pf' in line or b'lapped' in line:
            yield last, 0, 'main', line


def mirror_stream(run, entry_pid, entry_prefix, nth=0):
    """Mirror lines of one session mapped into main prefix space (epoch - offset)."""
    import binascii
    rx = re.compile(rb'^\d+\.\d+ PHASE3_ACK sys-buf off=[0-9a-f]+ len=[0-9a-f]+ ([0-9a-f]*)$')
    st = re.compile(rb'^\[(\d+) ms\] (\S+) (\S+): (.*)$', re.S)
    msgs = []
    with open(run / 'loader-ack-9634.log', 'rb') as f:
        for raw in f:
            m = rx.match(raw.rstrip(b'\n'))
            if not m:
                continue
            s = st.match(binascii.unhexlify(m[1]).rstrip(b'\n'))
            if s and (s[4].startswith((b'pf ', b'pfb ', b'compositor entry')) or b'lapped' in s[4]):
                msgs.append((int(s[1]), s[4]))
    entries = [i for i, (_, txt) in enumerate(msgs) if txt.startswith(b'compositor entry pid=%d ' % entry_pid)]
    lo = entries[nth]
    nxt = next((i for i in range(lo + 1, len(msgs)) if msgs[i][1].startswith(b'compositor entry')), len(msgs))
    offset = msgs[lo][0] - entry_prefix
    return [(epoch - offset, 1, 'mirror', txt) for epoch, txt in msgs[lo:nxt]], offset


def run_s110(asm=None, keep=True, mirror=True):
    kinds = load_kinds()
    asm = asm or records.WindowAssembler(kinds, records.ClockModel(), boot=1)
    mm, lo, hi = session_slice(MAIN_RUN / 'logs-9530.log', 110)
    entry_prefix = prefix_of(mm[lo:lo + 200].split(b'\n')[0])
    streams = [main_stream(mm, lo, hi)]
    if mirror:
        mir, _ = mirror_stream(MAIN_RUN, 110, entry_prefix)
        streams.append(iter(mir))
    merged = heapq.merge(*streams, key=lambda x: (x[0], x[1]))
    out = []
    records_seen = [0]
    n = 0
    t0 = time.time()
    last = 0
    for prefix, _, source, line in merged:
        asm.feed_line(source, prefix, line)
        last = prefix
        n += 1
        if n % 256 == 0:
            for item in asm.completed():
                if keep:
                    out.append(item)
                else:
                    records_seen[0] += len(item[1].get('t', ()))
    asm.flush(last)
    for item in asm.completed():
        if keep:
            out.append(item)
        else:
            records_seen[0] += len(item[1].get('t', ()))
    return asm, (out if keep else records_seen[0]), time.time() - t0


@unittest.skipIf(SKIP_REAL, 'collector run not available')
class RealS110(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.asm, cls.items, cls.seconds = run_s110()
        cls.wins = by_win(cls.items)
        cls.rows = {(w, r[1]): r for w, it in cls.wins.items() for r in it[2]}

    def test_every_non_lap_window_received_equals_declared(self):
        bad = [(k, r[4], r[5], r[12]) for k, r in self.rows.items() if r[4] != r[5] and r[12] != 'partial-lap']
        self.assertEqual(bad, [])
        lap = [k for k, r in self.rows.items() if r[12] == 'partial-lap']
        self.assertTrue(lap)

    def test_state_census_first_174_windows(self):
        ids = sorted(self.wins)
        first = [w for w in ids if w < ids[0] + 174 + 0][:174]
        counts = Counter(self.rows[w, layer][12] for w in ids if w in range(ids[0], ids[0] + 174)
                         for layer in pa.LAYERS if (w, layer) in self.rows)
        # 174 consecutive windows x 3 layers
        self.assertEqual(sum(counts.values()), 174 * 3, counts)
        self.assertEqual((counts['complete'], counts['partial-lap']), (504, 18), counts)

    def test_headerless_core_windows_use_mirror_headers(self):
        kn = {name: k for k, name in self.asm.kinds[1]['core'].items()}
        for wid in (96, 105, 125, 128, 131, 132, 212, 217):
            row = self.rows[wid, 'core']
            # the header exists only in the mirror (declared > 0); the main copy
            # lost lines to a lap, so the window itself is partial-lap or complete
            self.assertGreater(row[4], 0, (wid, row))
            self.assertIn(row[12], ('complete', 'partial-lap'), (wid, row))
            rows = self.wins[wid][1]
            # guest-endpoint (role 256) THR_CPU samples: one per guest thread tick
            n = sum(1 for k, l, a in zip(rows['kind'], rows['layer'], rows['a'])
                    if l == 0 and k == kn['THR_CPU'] and a == 256)
            self.assertTrue(764 <= n <= 852, (wid, n))

    def test_rows_sorted_and_layers_consistent(self):
        for wid in sorted(self.wins)[:40]:
            rows = self.wins[wid][1]
            t = rows['t']
            self.assertTrue(all(t[i] <= t[i + 1] for i in range(len(t) - 1)), wid)
            self.assertEqual(len(rows['win']), len(t))
            n = sum(r[5] for r in self.wins[wid][2])
            self.assertEqual(n, len(t))

    def test_session_totals(self):
        self.assertEqual(self.asm.stats['bad chunks'], 0)
        total = sum(len(it[1]['t']) for it in self.items if it[0] is not None)
        self.assertGreater(total, 7_000_000)


@unittest.skipIf(SKIP_REAL, 'collector run not available')
class RealIdentityCoverage(unittest.TestCase):
    def test_unresolved_share_per_core_kind(self):
        """Not an assertion of perfection: guards the per-kind tid-space table."""
        kinds = load_kinds()
        asm = records.WindowAssembler(kinds, records.ClockModel(), boot=0)
        mm, lo, hi = session_slice(MAIN_RUN / 'logs-9530.log', 6837)
        for prefix, _, source, line in main_stream(mm, lo, hi):
            asm.feed_line(source, prefix, line)
        asm.flush()
        kn = {k: name for name, k in ((n, k) for k, n in kinds[1]['core'].items())}
        unresolved = Counter()
        total = Counter()
        for item in asm.completed():
            if item[0] is None:
                continue
            r = item[1]
            for i in range(len(r['t'])):
                if r['layer'][i] != 0:
                    continue
                name = kn.get(r['kind'][i], hex(r['kind'][i]))
                total[name] += 1
                if r['ident'][i] == 4:
                    unresolved[name] += 1
        big = {k: unresolved[k] / total[k] for k in total if total[k] > 500 and unresolved[k] / total[k] > 0.15}
        self.assertEqual(big, {}, 'kinds with >15% unresolved tids')


def bench():
    kinds = load_kinds()
    mm, lo, hi = session_slice(MAIN_RUN / 'logs-9530.log', 110)
    chunks = []
    bases = {}
    for line in mm[lo:hi].split(b'\n'):
        m = WIN.search(line)
        if m:
            bases[m[1].decode(), int(m[2])] = int(m[3])
            continue
        m = PFB.search(line)
        if m:
            chunks.append((m[1].decode(), int(m[2]), int(m[3]), m[4] is not None, m[5]))
    total = sum(c[2] for c in chunks)
    todo = [(n, ab, p, bases.get((layer, w), 0)) for layer, w, n, ab, p in chunks]
    t0 = time.time()
    cols, status = decode_native(todo)
    dt = time.time() - t0
    print(f's110 decode alone: {len(cols[0]):,} of {total:,} records in {dt:.2f}s = {len(cols[0]) / dt:,.0f} rec/s '
          f'({len(chunks):,} chunks, {sum(1 for s in status if s)} rejected, native={native.available()})')
    asm, rec, seconds = run_s110(keep=False)
    print(f's110 assembler end-to-end (merge of both copies, parsing, decode, clocks, identity, sort): '
          f'{rec:,} records in {seconds:.1f}s = {rec / seconds:,.0f} rec/s')
    import resource
    print('peak RSS MB', resource.getrusage(resource.RUSAGE_SELF).ru_maxrss // 1024)
    print('stats', dict(asm.stats))


class AmbiguousIdentity(unittest.TestCase):
    def maps(self, entries):
        return records.WindowAssembler._maps(None, entries)

    def test_ambiguous_bsd_thread_gets_no_arbitrary_tgid(self):
        entries = {(0, 100, 0, 5): records.SRC_THR_RECORD,          # role entry: comm 5, no process
                   (11, 100, 43, 6): records.SRC_LINE, (12, 100, 37, 7): records.SRC_LINE}
        _, bm = self.maps(entries)
        i = bm.find(100)
        self.assertEqual((bm.tgid[i], bm.comm[i], bm.ident[i]), (0, 5, native.IDENT_AMBIGUOUS))

    def test_ambiguous_without_role_comm_is_unresolved(self):
        entries = {(11, 100, 43, 6): records.SRC_LINE, (12, 100, 37, 7): records.SRC_LINE}
        _, bm = self.maps(entries)
        i = bm.find(100)
        self.assertEqual((bm.tgid[i], bm.comm[i], bm.ident[i]), (0, 0, native.IDENT_AMBIGUOUS))

    def test_ambiguous_guest_tid_and_unambiguous_stay_resolved(self):
        gm, bm = self.maps({(9, 0, 43, 6): records.SRC_LINE, (9, 0, 37, 7): records.SRC_LINE,
                            (0, 200, 50, 8): records.SRC_LINE})
        i = gm.find(9)
        self.assertEqual((gm.tgid[i], gm.comm[i], gm.ident[i]), (0, 0, native.IDENT_AMBIGUOUS))
        j = bm.find(200)
        self.assertEqual((bm.tgid[j], bm.comm[j], bm.ident[j]), (50, 8, native.IDENT_EXACT))


if __name__ == '__main__':
    if len(sys.argv) > 1 and sys.argv[1] == 'bench':
        bench()
    else:
        unittest.main()
