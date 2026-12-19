#!/usr/bin/env python3
"""pfview's view of the always-on per-syscall stage profile (core ps5_prof.c dump_sysprof, kernel asm/sysprof.h): the `ps5: sysprof` / `ps5: pri ceiling cycles` lines become series with the right keys,
units and kinds, and the overview's rows (overview.sysprof_rows) are built from them.  Synthetic; runs anywhere:
    PYTHONPATH=ps5/pf python3 -m unittest tests/pfview_sysprof.py
"""
import os
import sys
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
for cand in (os.path.join(HERE, '..', 'ps5', 'pf'), os.path.join(HERE, '..', 'pf')):
    if os.path.isdir(os.path.join(cand, 'pfview')):
        sys.path.insert(0, os.path.abspath(cand))
        break

from pfview import families as FAM          # noqa: E402
from pfview import overview, syscall_names  # noqa: E402
from pfview import text as T                # noqa: E402

PRE = 'ps5wl-compositor: [../../../compositor/src/session_ps5.c:158] guest-console: '
HZ = 1_600_000_000


class Clk(T._PrefixClock):
    tsc_hz = HZ


def feed(tp, t_ms, lines):
    for i, line in enumerate(lines):
        tp.feed_line('main', t_ms + i, PRE + line)


WINDOW = [
    'ps5: sysprof window seq=7 ms=16000 calls=1000000',
    'ps5: sysprof call nr=480 n=1000000 share=1000',
    'ps5: sysprof stage nr=480 acq=100 bind=1163 import=412 prebody=281',
    'ps5: sysprof stage2 nr=480 body=3400 export=605 unbind=0 release=160 park=40 put=120',
    'ps5: sysprof bind nr=480 sw=300 post=500 pre=363 get=250 beg=113',
    'ps5: sysprof tail nr=480 transport=2461 wall=9000 p50=2048 p99=16384 max=987654',
    'ps5: sysprof call nr=202 n=400000 share=420',
    'ps5: sysprof stage nr=202 acq=110 bind=1200 import=400 prebody=300',
    'ps5: sysprof stage2 nr=202 body=2000 export=600 unbind=0 release=150',
    'ps5: sysprof tail nr=202 transport=2500 wall=7000 p50=2048 p99=8192 max=555555',
    'ps5: sysprof call nr=228 n=300000 share=250',
    'ps5: sysprof tail nr=228 transport=2300 wall=6000 p50=2048 p99=4096 max=44444',
    'ps5: sysprof hist b=0 n=1/2/3/4/5/6',
    'ps5: sysprof hist b=6 n=7/8/9/10/11/12',
    'ps5: pri ceiling cycles lock_n=500 lock_avg=1027 lock_max=90000 end_n=400 end_avg=640 end_max=70000',
]


def series(tp):
    tab = {r[0]: r for r in tp.series_table()}
    out = {}
    for sid, t, v, src in tp.drain_points():
        r = tab[sid]
        out.setdefault((r[1], r[2], r[3]), []).append(v)
    return out, tab


class Families(unittest.TestCase):
    def test_lines_become_series(self):
        tp = T.TextParser(FAM.FamilyTable(), Clk())
        feed(tp, 1000, WINDOW)
        p, tab = series(tp)
        self.assertEqual(p[('ps5: sysprof call', 'nr=480', 'n')], [1000000])
        self.assertEqual(p[('ps5: sysprof call', 'nr=202', 'share')], [420])
        self.assertAlmostEqual(p[('ps5: sysprof stage', 'nr=480', 'bind')][0], 1163 / HZ)         # cycles become seconds
        self.assertAlmostEqual(p[('ps5: sysprof stage2', 'nr=202', 'release')][0], 150 / HZ)
        self.assertAlmostEqual(p[('ps5: sysprof bind', 'nr=480', 'pre')][0], 363 / HZ)
        self.assertAlmostEqual(p[('ps5: sysprof bind', 'nr=480', 'sw')][0], 300 / HZ)
        self.assertAlmostEqual(p[('ps5: sysprof tail', 'nr=480', 'p99')][0], 16384 / HZ)
        self.assertAlmostEqual(p[('ps5: sysprof tail', 'nr=480', 'wall')][0], 9000 / HZ)
        self.assertEqual(p[('ps5: sysprof window', '', 'calls')], [1000000])
        self.assertEqual(p[('ps5: sysprof hist', 'b=6', 'n.b0')], [7])
        self.assertEqual(p[('ps5: sysprof hist', 'b=6', 'n.b5')], [12])
        self.assertEqual(p[('ps5: sysprof hist', 'b=0', 'n.b3')], [4])
        self.assertAlmostEqual(p[('ps5: pri ceiling cycles', '', 'lock_avg')][0], 1027 / HZ)
        self.assertEqual(p[('ps5: pri ceiling cycles', '', 'end_n')], [400])
        kinds = {(r[1], r[2], r[3]): r[4] for r in tab.values()}
        self.assertEqual(kinds[('ps5: sysprof tail', 'nr=480', 'transport')], 'interval_value')
        self.assertEqual(kinds[('ps5: sysprof tail', 'nr=480', 'max')], 'gauge')
        self.assertEqual(kinds[('ps5: sysprof hist', 'b=0', 'n.b0')], 'histogram_bucket')
        self.assertEqual(kinds[('ps5: pri ceiling cycles', '', 'lock_n')], 'counter')

    def test_every_sysprof_line_is_a_checked_family_without_undeclared_fields(self):
        tp = T.TextParser(FAM.FamilyTable(), Clk())
        feed(tp, 1000, WINDOW)
        series(tp)
        self.assertEqual({k: v for k, v in tp.undeclared.items() if k[0].startswith(('ps5: sysprof', 'ps5: pri ceiling cycles'))}, {})
        self.assertEqual(tp.counts['typed_lines'], len(WINDOW))


class FakeS:
    """The slice of aggregate.SeriesSet the rows use."""
    def __init__(self, tp):
        self.tab = tp.series_table()
        self.pts = {}
        for sid, t, v, src in tp.drain_points():
            ts, vs = self.pts.setdefault(sid, ([], []))
            ts.append(t)
            vs.append(v)

    def find(self, family, field, key=None):
        return [r[0] for r in self.tab if r[1] == family and r[3] == field and (key is None or (key(r[2]) if callable(key) else r[2] == key))]

    def keys(self, family, field):
        return sorted({r[2] for r in self.tab if r[1] == family and r[3] == field})

    def points(self, sid):
        return self.pts.get(sid, ([], []))


class Ctx:
    def __init__(self, S):
        self.S = S


class Rows(unittest.TestCase):
    @staticmethod
    def build(lines):
        tp = T.TextParser(FAM.FamilyTable(), Clk())
        feed(tp, 1000, lines)
        feed(tp, 17000, lines)
        S = FakeS(tp)
        made = []

        def s_gauge(name, family, fields, scale=1.0, key=None, how='sum', layer=None):
            made.append((name, family, tuple(fields), scale, key))
            sids = [s for f in fields for s in S.find(family, f, key)]
            return overview.Trace(name, lambda c, sids=sids, scale=scale: overview.gauge_pieces(c.S, sids, how, scale) if sids else [], 'series', layer, sids)
        return S, overview.sysprof_rows(S, s_gauge), made

    def test_rows_and_traces(self):
        S, rows, made = self.build(WINDOW)
        labels = [r.label for r in rows]
        self.assertEqual(labels[:5], ['syscall stages, all calls (mean per call)', 'syscall bind stage split, all calls (mean per call)', 'syscall release split, all calls (mean per call)',
                                      'syscall transport per call, all calls', 'syscalls counted per window'])
        self.assertIn('transport per call by syscall', labels)
        self.assertIn('real-time lend: thread-locked decision / end (mean)', labels)
        stages = rows[0].traces
        self.assertEqual([t.name for t in stages], ['acq', 'bind', 'import', 'prebody', 'body', 'export', 'unbind', 'release'])
        # the stage means of all calls, in us, one point per print
        pieces = {t.name: t.build(Ctx(S)) for t in stages}
        self.assertAlmostEqual(pieces['bind'][0][2], 1163 / HZ * 1e6)
        self.assertEqual(len(pieces['bind']), 2)
        heavy = next(r for r in rows if r.label == 'transport per call by syscall')
        self.assertEqual([t.name for t in heavy.traces], ['futex', 'clock_gettime'])            # only the syscalls the session has, named
        self.assertAlmostEqual(heavy.traces[0].build(Ctx(S))[0][2], 2500 / HZ * 1e6)
        share = next(r for r in rows if r.label == 'share of all transport by syscall')
        self.assertAlmostEqual(share.traces[0].build(Ctx(S))[0][2], 42.0)                      # per mille -> %
        ranks = next(r for r in rows if r.label.startswith('share of all transport: largest three'))
        self.assertEqual([round(t.build(Ctx(S))[0][2], 3) for t in ranks.traces[:2]], [42.0, 25.0])
        self.assertEqual(ranks.traces[2].build(Ctx(S)), [])                                  # only two syscalls in the window: no third
        top = next(r for r in rows if r.label.startswith('syscall number of the largest'))
        self.assertEqual(top.traces[0].build(Ctx(S))[0][2], 202)
        self.assertIn(('lend decision', 'ps5: pri ceiling cycles', ('lock_avg',), 1e6, None), made)

    def test_no_sysprof_series_no_rows(self):
        S, rows, _ = self.build(['ps5: sysprof window seq=1 ms=16000 calls=0'])
        self.assertEqual(rows, [])

    def test_names(self):
        self.assertEqual([syscall_names.name(n) for n in (0, 1, 202, 228, 479, 480, 461 + 30)], ['read', 'write', 'futex', 'clock_gettime', 'other', 'all', 'nr491'])


if __name__ == '__main__':
    unittest.main()
