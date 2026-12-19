"""Tests for the pfview overview (svg.py, overview.py, aggregate.py) and the text report (report.py).

Run on kvmhost only (no scratch files on the workstation):
  cd /root/pfview/src/pf && python3 -m unittest -v /root/pfview/src/tests/pfview_overview.py

Scratch space is $PFVIEW_TEST_TMP (default /root/pfview/test-tmp).  The synthetic classes build a small store
with the real StoreWriter; the integration classes read the real stores under /root/pfview/store and are
skipped when those are absent.  Rendered outputs of the integration classes go to /root/pfview/out.
"""

import os
import shutil
import sys
import time
import unittest
import xml.etree.ElementTree as ET
from array import array

HERE = os.path.dirname(os.path.abspath(__file__))
for cand in (os.path.join(HERE, '..', 'ps5', 'pf'), os.path.join(HERE, '..', 'pf'), HERE):
    if os.path.isdir(os.path.join(cand, 'pfview')):
        sys.path.insert(0, os.path.abspath(cand))
        break

from pfview import aggregate, overview, report, store, svg, viewspec  # noqa: E402

NS = 1_000_000_000
TMP_ROOT = os.environ.get('PFVIEW_TEST_TMP', '/root/pfview/test-tmp')
ROOT = '/root/pfview'
RUN = 'collect-pf95b-20261214T222032Z'
S6837 = 'b3-p6837-2805240'
S105 = 'b0-p105-486865'
S110 = 'b3-p110-218689'
FAKE_RUN, FAKE_SID = 'run-x', 'sess-y'


def scratch(name):
    path = os.path.join(TMP_ROOT, name)
    if os.path.exists(path):
        shutil.rmtree(path)
    os.makedirs(path)
    return path


def parse_svg(path):
    with open(path, encoding='utf-8') as f:
        text = f.read()
    ET.fromstring(text)           # raises on malformed XML
    return text


# ------------------------------------------------------------------------------------------------------------------

class SvgTests(unittest.TestCase):
    def test_png_round_trip(self):
        w, h = 5, 3
        px = bytearray()
        for y in range(h):
            for x in range(w):
                px += bytes((x * 40, y * 80, 7, 255 if (x + y) % 2 else 0))
        data = svg.png_rgba(w, h, bytes(px))
        self.assertEqual(svg.png_decode_rgba(data), (w, h, bytes(px)))
        with self.assertRaises(ValueError):
            svg.png_rgba(2, 2, b'\0' * 3)

    def test_svg_is_well_formed_and_escapes(self):
        s = svg.Svg(100, 50)
        s.text(1, 2, 'a<b & "c"')
        a = s.hatch('#123')
        b = s.hatch('#123')
        self.assertEqual(a, b)
        s.rect(0, 0, 10, 10, a)
        s.polyline([(0, 0), (1, 2.5), (3, 1)], '#000')
        s.image_png(0, 0, 4, 4, svg.png_rgba(1, 1, b'\1\2\3\4'))
        root = ET.fromstring(str(s))
        self.assertTrue(root.tag.endswith('svg'))
        self.assertEqual(str(s).count('<pattern'), 1)
        self.assertIn('a&lt;b &amp; &quot;c&quot;', str(s))

    def test_colormap_clamps_and_is_monotone_in_brightness(self):
        self.assertEqual(svg.colormap(-1), svg.colormap(0))
        self.assertEqual(svg.colormap(2), svg.colormap(1))
        self.assertEqual(svg.colormap(float('nan')), svg.colormap(0))
        lum = [sum(svg.colormap(i / 20)) for i in range(21)]
        self.assertEqual(lum, sorted(lum))

    def test_nice_step(self):
        self.assertEqual(svg.nice_step(100, 10), 10.0)
        self.assertEqual(svg.nice_step(416, 12), 50.0)
        self.assertEqual(svg.nice_step(0.5, 5), 0.1)


class FakeSeries:
    def __init__(self, data):
        self.data = data

    def points(self, sid):
        return self.data.get(sid, ([], []))


class PieceTests(unittest.TestCase):
    def test_rate_pieces_reset_breaks_and_scale(self):
        S = FakeSeries({1: ([0, 2 * NS, 4 * NS, 6 * NS], [0, 20, 40, 5])})
        p = overview.rate_pieces(S, [1], scale=2.0)
        self.assertEqual(p, [(0, 2 * NS, 20.0), (2 * NS, 4 * NS, 20.0)])   # the reset (40 -> 5) is dropped

    def test_rate_pieces_sum_across_series(self):
        S = FakeSeries({1: ([0, 2 * NS], [0, 10]), 2: ([0, 2 * NS + 100], [0, 30])})
        p = overview.rate_pieces(S, [1, 2])
        self.assertEqual(len(p), 1)
        self.assertAlmostEqual(p[0][2], 20.0, places=3)

    def test_gauge_pieces_combine(self):
        S = FakeSeries({1: ([NS, 10 * NS], [1.0, 2.0]), 2: ([NS + 1000, 10 * NS], [5.0, 1.0])})
        self.assertEqual([p[2] for p in overview.gauge_pieces(S, [1, 2], 'max')], [5.0, 2.0])
        self.assertEqual([p[2] for p in overview.gauge_pieces(S, [1, 2], 'sum')], [6.0, 3.0])

    def test_interval_pieces_uses_ms_or_previous_line(self):
        ft = [16 * NS, 32 * NS, 80 * NS]
        S = FakeSeries({1: (ft, [160.0, 320.0, 100.0]), 2: ([16 * NS + 10, 32 * NS], [16000.0, 0.0])})
        p = overview.interval_pieces(S, [1], [2])
        self.assertEqual(p[0], (0, 16 * NS, 10.0))              # ms=16000 -> 160 frames / 16 s
        self.assertAlmostEqual(p[1][2], 20.0)                   # ms 0 is ignored -> previous line gives 16 s
        self.assertEqual(len(p), 2)                             # 48 s since the previous line: no interval

    def test_split_runs_holes_and_none(self):
        pieces = [(0, 1, 1.0), (1, 2, 2.0), (10, 11, 3.0), (11, 12, None), (12, 13, 4.0)]
        runs, holes, longs = overview.split_runs(pieces, 3, 0, 20)
        self.assertEqual(holes, [(2, 10), (13, 20)])
        self.assertEqual([len(r) for r in runs], [2, 1, 1])     # None breaks the line but is not a hole
        runs, holes, longs = overview.split_runs([], 3, 0, 20)
        self.assertEqual(holes, [(0, 20)])
        runs, holes, longs = overview.split_runs([(0, 1, 1.0)], None, 0, 20)
        self.assertEqual(holes, [])
        runs, holes, longs = overview.split_runs([(0, 9, 1.0), (9, 10, 2.0)], 3, 0, 10, coarse=3)
        self.assertEqual(longs, [(0, 9, 1.0)])


# ------------------------------------------------------------------------------------------------------------------
# synthetic store

KINDS = {
    'core': {'1': {'name': 'THR', 'doc': ''}, '2': {'name': 'THR_CPU', 'doc': ''},
             '1289': {'name': 'DRM_ATOMIC', 'doc': ''}, '1552': {'name': 'MEM_BLK_QUEUE', 'doc': ''}},
    'gpud': {'5360': {'name': 'THR_CPU', 'doc': ''}, '4356': {'name': 'VIRGL_RING_BATCH', 'doc': ''}},
    'comp': {'5360': {'name': 'THR_CPU', 'doc': ''}},
}
STRINGS = ['', 'game', 'core-gpu-worker', 'Virtual-1']
# window k: t0 = k * 4 s; zero DRM_ATOMIC run in windows 4..6 (window 5 partial-lap); window 9 never captured
ATOMIC = [3, 3, 3, 3, 0, 0, 0, 2, 2, None, 2, 2]


def build_fake_store(root):
    w = store.StoreWriter(os.path.join(root, 'store'), FAKE_RUN, FAKE_SID)
    for k, n_atomic in enumerate(ATOMIC):
        if n_atomic is None:
            continue
        t0 = k * 4 * NS
        t1 = t0 + NS // 8
        cols = {name: array(code) for name, code, _ in store.REC_COLUMNS}

        def rec(layer, kind, a=0, b=0, c=0, dur=0, tgid=0, comm=0, tid=1):
            for name, v in (('win', 100 + k), ('layer', layer), ('kind', kind), ('t', t0 + 1000), ('dur', dur),
                            ('tid', tid), ('a', a), ('b', b), ('c', c), ('tgid', tgid), ('comm', comm), ('ident', 0)):
                cols[name].append(v)
        for _ in range(n_atomic):
            rec(0, 1289, dur=1000, tgid=5, comm=3)
        rec(0, 2, a=256, b=50_000_000, tgid=77, comm=1)            # guest process 77: 50 ms CPU
        rec(0, 2, a=257, b=10_000_000, comm=2)                     # host thread
        rec(0, 1552, dur=2000)
        rec(2, 5360, a=1, b=5_000_000, comm=2)
        state = 'partial-lap' if k == 5 else 'complete'
        rows = [(100 + k, 'core', t0, t1, 10, 10, 0, 0, 1, 0, 0, 0, state),
                (100 + k, 'comp', t0, t1, 10, 10, 0, 0, 1, 0, 0, 0, 'complete')]
        w.add_window((0, 100 + k), cols, rows)
    table = [(0, 'ps5: gpu sc window', '', 'frames', 'interval_value', '', 'unknown'),
             (1, 'ps5: gpipe win', '', 'ms', 'interval_value', 'ms', 'unknown'),
             (2, 'ps5: gpipe win', '', 'frames', 'interval_value', '', 'unknown')]
    sysprof = [('ps5: sysprof stage', f) for f in ('acq', 'bind', 'import', 'prebody')] + [('ps5: sysprof stage2', f) for f in ('body', 'export', 'unbind', 'release')] + \
              [('ps5: sysprof tail', f) for f in ('transport', 'wall', 'p50', 'p99')]
    for i, (fam, field) in enumerate(sysprof):
        table.append((3 + i, fam, 'nr=480', field, 'interval_value', 's', 'unknown'))
    table.append((3 + len(sysprof), 'ps5: sysprof window', '', 'calls', 'interval_value', '', 'unknown'))
    w.set_series_table(table)
    pts = []
    for i in range(1, 11):
        pts += [(0, i * 4 * NS, 240.0, 0), (1, i * 4 * NS, 4000.0, 0), (2, i * 4 * NS, 240.0, 0)]
        pts += [(3 + j, i * 4 * NS, (j + 1) * 1e-7, 0) for j in range(len(sysprof))] + [(3 + len(sysprof), i * 4 * NS, 1_000_000.0, 0)]
    w.add_points(pts)
    w.add_events([(9 * NS, 'prefix', 'crash', 'guest-process', 'drkonqi coredump'),
                  (3 * NS, 'prefix', 'journal', 'guest-process', 'noise'),
                  (20 * NS, 'prefix', 'lap', 'compositor', 'ps5log: client lapped, lost 7 lines'),
                  (-3 * NS, 'prefix', 'launch', 'launcher', 'launch before the first window'),
                  (50 * NS, 'prefix', 'session-end', 'launcher', 'session ended after the last window')])
    meta = {'run': FAKE_RUN, 'session_id': FAKE_SID, 'end_class': 'clean',
            'capability': {'layers': {'core': 'on', 'comp': 'on', 'gpud': 'off', 'hcpu': 'enabled-but-failed'}},
            'bundle': {'kernel': 'k', 'frontend': 'f'}, 'sources': {'kind': 'synthetic'}}
    w.finalize(meta, KINDS, STRINGS)


class SyntheticTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.root = scratch('overview-synth')
        build_fake_store(cls.root)
        cls.path = viewspec.store_dir(cls.root, FAKE_RUN, FAKE_SID)
        cls.agg = aggregate.Agg(store.Store(cls.path)).scan()
        cls.out = os.path.join(cls.root, 'out')

    def test_cadence_and_windows(self):
        self.assertEqual(self.agg.cadence_ns, 4 * NS)
        self.assertEqual(len(self.agg.windows), 11)               # window 9 was never captured
        self.assertTrue(self.agg.usable(100, 'core'))
        self.assertFalse(self.agg.usable(105, 'core'))             # partial-lap

    def test_frame_gap_run_and_margins(self):
        runs = self.agg.frame_gap_runs(self.agg.windows)
        self.assertEqual(len(runs), 1)
        lo, hi, n, ncomp, olo, ohi = runs[0]
        self.assertEqual((lo, n, ncomp), (4 * 4 * NS, 3, 2))       # windows 4, 5 (partial, zero), 6
        self.assertEqual(hi, 6 * 4 * NS + NS // 8)
        self.assertEqual(olo, 3 * 4 * NS + NS // 8)                # end of the last non-zero window
        self.assertEqual(ohi, 7 * 4 * NS)                          # start of the first non-zero window after

    def test_hole_of_missing_window_ends_no_run_and_is_not_zero(self):
        k = self.agg.kind_ids[(0, 'DRM_ATOMIC')]
        self.assertNotIn(109, self.agg.win_by_id)
        self.assertEqual(self.agg.cnt.get((109, 0, k), 0), 0)      # absent window: no counts, but also no window

    def test_cpu_grouping_and_labels(self):
        wins = self.agg.windows
        tot = self.agg.proc_cpu(wins)
        self.assertEqual(tot[('g', 77)], 50_000_000 * 10)          # the partial-lap window is excluded
        self.assertEqual(self.agg.proc_label(('g', 77)), 'game [77]')
        self.assertEqual(tot[('n', 'core', 'core-gpu-worker')], 10_000_000 * 10)
        self.assertEqual(tot[('n', 'comp', 'core-gpu-worker')], 5_000_000 * 11)

    def test_overview_svg(self):
        spec = viewspec.default(FAKE_RUN, FAKE_SID, self.root)
        names = overview.run(spec, self.root, self.out)
        self.assertEqual(names, ['overview.svg'])
        text = parse_svg(os.path.join(self.out, 'overview.svg'))
        self.assertIn('frame gap 16', text)                        # the zero-DRM_ATOMIC run
        self.assertIn('not recorded', text)                        # gpud layer is off
        self.assertIn('data:image/png;base64,', text)              # CPU heat strip
        self.assertIn('url(#hatch', text)                          # no-data hatching
        self.assertIn('guest scanout (gpu sc window frames)', text)
        self.assertIn('syscall transport (sysprof)', text)         # the always-on syscall stage profile group
        self.assertIn('syscall stages, all calls (mean per call)', text)
        self.assertIn('syscall transport per call, all calls', text)

    def test_whole_session_report_and_overview_include_launch_and_session_end(self):
        spec = viewspec.default(FAKE_RUN, FAKE_SID, self.root)
        out = os.path.join(self.root, 'whole')
        report.run(spec, self.root, out)
        with open(os.path.join(out, 'report.txt')) as f:
            text = f.read()
        self.assertIn('launch before the first window', text)
        self.assertIn('session ended after the last window', text)
        self.assertEqual(text.count('VIEW-SPEC INTERVAL'), 0)      # the whole session is one section
        overview.run(spec, self.root, out)
        svg_text = parse_svg(os.path.join(out, 'overview.svg'))
        self.assertIn('guest -3.0', svg_text)

    def test_overview_interval_spec(self):
        spec = viewspec.default(FAKE_RUN, FAKE_SID, self.root)
        spec['t_from_ns'], spec['t_to_ns'] = 12 * NS, 30 * NS
        spec = viewspec.load(spec)
        out = viewspec.view_dir(self.root, FAKE_RUN, FAKE_SID, spec)
        self.assertIn('views', out)
        overview.run(spec, self.root, out)
        text = parse_svg(os.path.join(out, 'overview.svg'))
        self.assertIn('guest 12.0', text)

    def test_report(self):
        spec = viewspec.default(FAKE_RUN, FAKE_SID, self.root)
        spec['t_from_ns'], spec['t_to_ns'] = 12 * NS, 30 * NS
        spec = viewspec.load(spec)
        out = os.path.join(self.root, 'rep')
        self.assertEqual(report.run(spec, self.root, out), ['report.txt'])
        with open(os.path.join(out, 'report.txt')) as f:
            text = f.read()
        for needle in ('estimator:', 'SAMPLE total', 'WHOLE SESSION', 'VIEW-SPEC INTERVAL', 'COVERAGE',
                       'CPU PER PROCESS', 'SPAN TIME PER KIND', 'SPAN TIME PER SUBSYSTEM', 'FRAME SERIES', 'EVENTS',
                       'game [77]', 'gpud   off   -> not recorded', 'hcpu   enabled-but-failed   -> not recorded',
                       'partial-lap', 'drkonqi coredump', 'holes in the window sequence'):
            self.assertIn(needle, text, needle)
        self.assertNotIn('noise', text)                            # journal lines are counted, not listed
        self.assertIn('sampled 16.0 .. 24.1 s', text)              # frame gap, whole-session section
        self.assertIn('hcpu', text.split('SPAN TIME PER SUBSYSTEM')[1])


# ------------------------------------------------------------------------------------------------------------------
# real stores

def have(sid):
    return os.path.isfile(os.path.join(ROOT, 'store', RUN, sid, 'meta.json'))


def render_real(sid, name='overview'):
    spec = viewspec.default(RUN, sid, ROOT)
    out = viewspec.view_dir(ROOT, RUN, sid, spec)
    t = time.time()
    overview.run(spec, ROOT, out)
    dt_overview = time.time() - t
    t = time.time()
    report.run(spec, ROOT, out)
    dt_report = time.time() - t
    ov = os.path.join(out, 'overview.svg')
    rp = os.path.join(out, 'report.txt')
    print(f'\n[{sid}] overview.svg {dt_overview:.1f} s {os.path.getsize(ov):,} B; '
          f'report.txt {dt_report:.1f} s {os.path.getsize(rp):,} B', file=sys.stderr)
    return ov, rp


@unittest.skipUnless(have(S6837), 'store for s6837 not ingested')
class Session6837(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.ov, cls.rp = render_real(S6837)
        cls.text = parse_svg(cls.ov)
        with open(cls.rp) as f:
            cls.report = f.read()

    def test_ring_saturation_is_reported(self):
        self.assertIn('saturated (ring batch busy', self.text)
        self.assertRegex(self.text, r'saturated \(ring batch busy ≥ 90% of window\): (\d+) of 105')
        self.assertIn('saturated 334.7 .. 414.8 s', self.report)        # the late, sustained saturation
        self.assertIn('largest batch >= 130000 bytes', self.report)

    def test_frame_series_present_and_fall_late(self):
        for name in ('guest scanout', 'VideoOut flips', 'kwin DRM_ATOMIC', 'gpipe frames'):
            self.assertIn(name, self.report)
        agg = aggregate.Agg(store.Store(viewspec.store_dir(ROOT, RUN, S6837))).scan()
        S = aggregate.SeriesSet(agg.store)
        ctx = overview.Ctx(agg, S, *viewspec.session_bounds(agg.store.path), {})
        sc = [t for t in overview.frame_traces(ctx) if t.name.startswith('guest scanout')][0]
        S.load(sc.needs)
        p = [x for x in sc.build(ctx) if x[2] is not None]
        early = [x[2] for x in p if 30 * NS < x[1] < 250 * NS]
        late = [x[2] for x in p if x[1] > 340 * NS]
        self.assertTrue(early and late)
        self.assertGreater(sum(early) / len(early), 2.0 * sum(late) / len(late))

    def test_hcpu_is_not_recorded_never_zero(self):
        self.assertIn('hcpu   enabled-but-failed   -> not recorded', self.report)
        self.assertRegex(self.report, r'hcpu\s+-\s+not recorded')


@unittest.skipUnless(have(S110), 'store for s110 not ingested (python3 -m pfview ingest <run> --session b3-p110-218689)')
class Session110(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.ov, cls.rp = render_real(S110)
        cls.agg = aggregate.Agg(store.Store(viewspec.store_dir(ROOT, RUN, S110))).scan()

    def test_two_freezes_are_frame_gaps(self):
        runs = self.agg.frame_gap_runs(self.agg.windows)
        near = lambda x, lo, hi: lo * NS <= x <= hi * NS  # noqa: E731
        first = [r for r in runs if near(r[0], 283, 287) and near(r[1], 296, 301)]
        second = [r for r in runs if near(r[0], 303, 307) and near(r[1], 323, 329)]
        self.assertEqual(len(first), 1, runs[:6])
        self.assertEqual(len(second), 1, runs[:6])

    def test_overview_marks_them(self):
        spec = viewspec.default(RUN, S110, ROOT)
        spec['t_from_ns'], spec['t_to_ns'] = 240 * NS, 360 * NS
        spec = viewspec.load(spec)
        out = viewspec.view_dir(ROOT, RUN, S110, spec)
        overview.run(spec, ROOT, out)
        text = parse_svg(os.path.join(out, 'overview.svg'))
        self.assertIn('frame gap 285–', text)
        self.assertIn('frame gap 305–', text)


@unittest.skipUnless(have(S105), 'store for session 105 not ingested')
class Session105(unittest.TestCase):
    def test_renders_whole_session(self):
        ov, rp = render_real(S105)
        parse_svg(ov)
        self.assertGreater(os.path.getsize(ov), 100_000)


class FakeAgg:
    def __init__(self, events=(), usable=(), cpu=None):
        self.events, self._usable, self.cpu = list(events), set(usable), cpu or {}

    def usable(self, win, layer):
        return (win, layer) in self._usable


class DefectRegressionTests(unittest.TestCase):
    def test_drop_share_is_dropped_over_declared_plus_dropped(self):
        # `declared` counts only the kept records: 18040 kept, 84657 dropped -> 82.4 % lost, never 469 %
        self.assertAlmostEqual(overview.drop_share(84657, 18040), 84657 / (84657 + 18040))
        self.assertLessEqual(overview.drop_share(84657, 18040), 1.0)
        self.assertEqual(overview.drop_share(0, 0), None)
        self.assertEqual(overview.drop_share(5, 0), 1.0)

    def test_extend_to_events_covers_launch_and_session_end(self):
        agg = FakeAgg(events=[(-2_840_000_000, 'prefix', 'launch', 'm', 'l'), (418_550_000_000, 'prefix', 'session-end', 'm', 'e')])
        t0, t1 = overview.extend_to_events(agg, -1_340_000_000, 414_790_000_000)
        self.assertEqual(t0, -2_840_000_000)
        self.assertGreater(t1, 418_550_000_000)
        self.assertEqual(overview.extend_to_events(FakeAgg(), 5, 9), (5, 9))
        inside = FakeAgg(events=[(6, 'p', 'x', 's', 't')])
        self.assertEqual(overview.extend_to_events(inside, 5, 9), (5, 9))

    def test_flip_counter_reset_rebases(self):
        class S(FakeSeries):
            def find(self, name, unit):
                return [1] if name == 'VideoOut flip complete' else []
        agg = FakeAgg()
        agg.kind_ids = {}
        series = S({1: ([0, 2 * NS, 4 * NS, 6 * NS, 8 * NS], [0, 20, 5, 15, 25])})
        ctx = overview.Ctx(agg, series, 0, 8 * NS, {})
        build = next(t for t in overview.frame_traces(ctx) if t.name.startswith('VideoOut flips'))
        pieces = build.build(ctx)
        # 0->20 (10/s); the reset 20->5 is skipped; 5->15 and 15->25 are measured against the new base
        self.assertEqual([round(p[2], 3) for p in pieces], [10.0, 5.0, 5.0])

    def test_heat_no_data_is_not_zero(self):
        rows = [('g', 7), ('n', 'gpud', 'worker'), None]
        # window 1: core and gpud usable; window 2: core usable, gpud NOT usable; window 3: nothing usable
        usable = {(1, 'core'), (1, 'gpud'), (2, 'core')}
        cpu = {1: {('g', 7): 10_000_000, ('n', 'gpud', 'worker'): 4_000_000},
               2: {('g', 7): 20_000_000, ('n', 'gpud', 'worker'): 9_000_000}}
        agg = FakeAgg(usable=usable, cpu=cpu)
        wins = [dict(win=w, t0=(w - 1) * 10, t1=(w - 1) * 10 + 5) for w in (1, 2, 3)]
        sums, denom = overview.heat_matrix(agg, wins, rows, set(), 3, 10, 0)
        self.assertEqual(denom[0], [1, 1, 0])           # guest row: window 3 has no data
        self.assertEqual(denom[1], [1, 0, 0])           # gpud row: windows 2 and 3 have no data
        self.assertEqual(sums[1], [4.0, 0.0, 0.0])      # the unusable window's CPU is not added either
        self.assertEqual(denom[2], [1, 1, 0])           # 'other': any layer usable


if __name__ == '__main__':
    unittest.main()
