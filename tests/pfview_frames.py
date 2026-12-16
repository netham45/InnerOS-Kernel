#!/usr/bin/env python3
"""Tests for pfview frames.py, compare.py, layers.py and the pf_analyze gated-zero fix.

Unit tests are synthetic and run anywhere (the synthetic store goes under $PFVIEW_TMP, default
/root/pfview/frames-work; they are skipped when that directory does not exist). The integration
tests need the ingested stores on kvmhost:

    PYTHONPATH=/root/pfview/src/pf python3 tests/pfview_frames.py

Environment: PFVIEW_ROOT (default /root/pfview).
"""
import contextlib
import io
import json
import os
import shutil
import sys
import tempfile
import unittest
import xml.etree.ElementTree as ET
from array import array

HERE = os.path.dirname(os.path.abspath(__file__))
for cand in (os.path.join(HERE, '..', 'ps5', 'pf'), os.path.join(HERE, '..', 'pf')):
    if os.path.isdir(os.path.join(cand, 'pfview')):
        sys.path.insert(0, os.path.abspath(cand))
        break

import pf_analyze as pa                       # noqa: E402
from pfview import compare as C               # noqa: E402
from pfview import frames as F                # noqa: E402
from pfview import layers as L                # noqa: E402
from pfview.store import StoreWriter          # noqa: E402

ROOT = os.environ.get('PFVIEW_ROOT', '/root/pfview')
TMP = os.environ.get('PFVIEW_TMP', os.path.join(ROOT, 'frames-work'))
S6837 = os.path.join(ROOT, 'store', 'collect-pf95b-20261214T222032Z', 'b3-p6837-2805240')
PF7 = os.path.join(ROOT, 'store', 'pf7-20261209T032419Z', 'b0-p102-2588072')
MS = 1_000_000


# ------------------------------------------------------------ pf_analyze: gated zero

def render_cells(target):
    """The per-frame layer table cells of one frame with the given target layer."""
    frame = dict(scanout_ms=16.7, window=1, scanout=2, partial=False,
                 coverage=dict(core=1, gpud=1, comp=1),
                 layers=dict(target=target, wall_union_ms=dict(
                     guest_submit=1.0, transport=1.0, core_device=1.0, gpud=1.0, radv_cpu=1.0,
                     gpu=1.0, gpu_busy_observed=1.0, waits_paging=1.0, present=1.0)))
    buf = io.StringIO()
    with contextlib.redirect_stdout(buf):
        pa.print_layer_table(dict(frames=[frame], boundary=dict(source='x', candidates={})))
    cells = buf.getvalue().strip().splitlines()[-1].split()
    header = [n for n, _ in pa.LAYER_COLUMNS]
    return dict(zip(header, cells[1:1 + len(header)]))


class GatedZero(unittest.TestCase):
    def test_no_target_threads_observed_prints_dash(self):
        # the core profiled a process (tgid 7) but recorded none of its CPU or wait data
        guest = {1: dict(tgid=7, comm='game', spans_ms={})}
        self.assertIsNone(pa.game_layer(guest, {7}))
        cells = render_cells(pa.game_layer(guest, {7}))
        for col in ('tgt_cpu', 'vkd3d', 'venus_enc', 'tgt_offcpu'):
            self.assertEqual(cells[col], '-', col)
        self.assertNotIn('0.000', [cells[c] for c in ('tgt_cpu', 'tgt_offcpu')])

    def test_foreign_process_threads_are_ignored(self):
        guest = {1: dict(tgid=9, comm='other', host_cpu=dict(on_cpu_ms=5.0),
                         spans_ms={'off_cpu.futex': 2.0})}
        self.assertIsNone(pa.game_layer(guest, {7}))

    def test_cpu_observed_without_off_cpu_spans(self):
        guest = {1: dict(tgid=7, comm='game', host_cpu=dict(on_cpu_ms=5.0), spans_ms={})}
        layer = pa.game_layer(guest, {7})
        self.assertEqual(layer['cpu_ms'], 5.0)
        self.assertIsNone(layer['off_cpu_ms_max_thread'])
        cells = render_cells(layer)
        self.assertEqual(cells['tgt_cpu'], '5.000')
        self.assertEqual(cells['tgt_offcpu'], '-')

    def test_off_cpu_only(self):
        guest = {1: dict(tgid=7, comm='game', spans_ms={'off_cpu.futex': 2.5})}
        layer = pa.game_layer(guest, {7})
        self.assertIsNone(layer['cpu_ms'])
        self.assertEqual(layer['off_cpu_ms_max_thread'], 2.5)
        cells = render_cells(layer)
        self.assertEqual(cells['tgt_cpu'], '-')
        self.assertEqual(cells['tgt_offcpu'], '2.500')

    def test_recorded_zero_stays_zero(self):
        guest = {1: dict(tgid=7, comm='game', host_cpu=dict(on_cpu_ms=0.0),
                         spans_ms={'off_cpu.futex': 0.0})}
        layer = pa.game_layer(guest, {7})
        self.assertEqual(layer['cpu_ms'], 0.0)
        self.assertEqual(layer['off_cpu_ms_max_thread'], 0.0)
        self.assertEqual(render_cells(layer)['tgt_cpu'], '0.000')

    def test_layer_summary_omits_unrecorded_columns(self):
        frames = [dict(scanout_ms=16.0, layers=dict(target=None, wall_union_ms=dict(
            guest_submit=1.0, transport=None, core_device=None, gpud=None, radv_cpu=None, gpu=None,
            gpu_busy_observed=None, waits_paging=None, present=None)))]
        stats = pa.layer_summary(frames)
        self.assertNotIn('tgt_cpu', stats)
        self.assertNotIn('tgt_offcpu', stats)
        self.assertIn('submit', stats)


# ------------------------------------------------------------ layers.py

class Layers(unittest.TestCase):
    def test_tables_cover_the_analyzer_layers(self):
        self.assertEqual({name for name, _ in pa.LAYER_SPAN_PREFIXES}, set(L.LAYER_PATHS))
        for layer in L.STACK:
            self.assertIn(layer, L.LAYER_PATHS)
            self.assertIn(layer, L.COLORS)
        header = {name for name, _ in pa.LAYER_COLUMNS}
        self.assertTrue(set(L.COLUMN_LAYER) <= header)
        self.assertTrue(set(L.COLUMN_KINDS) <= header)

    def test_pathspec_matching(self):
        tree = ['a/b.c', 'a/d/e.c', 'a/dd.c', 'p/0049-x.patch', 'p/0067-y.patch']
        self.assertEqual(L.matches(tree, 'a/d'), ['a/d/e.c'])
        self.assertEqual(L.matches(tree, 'a/b.c'), ['a/b.c'])
        self.assertEqual(L.matches(tree, 'p/0067-*'), ['p/0067-y.patch'])
        self.assertEqual(L.git_pathspec('p/0067-*'), ':(glob)p/0067-*')

    def test_column_kinds(self):
        names = ['RADV_SUBMIT', 'RADV_GPU', 'VIRGL_RING_CMD', 'GPUD_LOCK', 'MEM_FAULT']
        self.assertEqual(L.column_kinds('gpud', names), ['GPUD_LOCK', 'VIRGL_RING_CMD'])
        self.assertEqual(L.column_kinds('gpu', names), ['RADV_GPU'])
        self.assertEqual(L.column_kinds('wait_paging', names), ['MEM_FAULT'])

    def test_venus_opcode_names(self):
        self.assertEqual(L.VENUS_OPCODES[18], 'vkQueueSubmit')
        self.assertEqual(L.VENUS_OPCODES[79], 'vkUpdateDescriptorSets')

    def test_code_list_reports_missing_repo(self):
        out = L.code_list({'kernel': '/nonexistent', 'frontend': '/nonexistent'},
                          {'kernel': 'a', 'frontend': 'b'}, {'kernel': 'c', 'frontend': 'd'},
                          layers=('gpud',))
        self.assertIn('error', out['gpud']['frontend'])
        self.assertNotIn('kernel', out['gpud'])

    @unittest.skipUnless(os.path.isdir(os.path.expanduser('~/lkl-freebsd/.git')) and
                         os.path.isdir(os.path.expanduser('~/ps5_wayland/.git')),
                         'needs both repos (workstation)')
    def test_paths_exist_at_the_pf76_pf97_commits(self):
        home = os.path.expanduser('~')
        rows = L.verify({'kernel': home + '/lkl-freebsd', 'frontend': home + '/ps5_wayland'},
                        {'kernel': ['d1a135a6390b875ada0fe4554e31750e80fef27d'],
                         'frontend': ['835171932234c7f43fed2d2f647fee29f618654b']})
        missing = [r[:3] for r in rows if not any(r[3])]
        self.assertEqual(missing, [])


# ------------------------------------------------------------ synthetic store

KINDS = {'core': {'1': {'name': 'DRM_RESOURCE_FLUSH', 'doc': ''},
                  '2': {'name': 'GPU_FRAME_STAGE', 'doc': ''}},
         'gpud': {'5': {'name': 'VIRGL_RING_CMD', 'doc': ''},
                  '6': {'name': 'VIRGL_RING_CMD_SUMMARY', 'doc': ''}},
         'comp': {}}
WIN_T0, WIN_T1 = 1_000 * MS, 1_125 * MS


def synthetic_store(root, session_id, with_summary=False, ring_ns=2 * MS, states=None):
    """Two 125 ms windows: three flushes each (two frames), one gpud ring command in frame 1."""
    writer = StoreWriter(root, 'synthetic', session_id)
    for wid in (10, 11):
        base = WIN_T0 + (wid - 10) * 4_000 * MS
        cols = {n: array(c) for n, c in (('win', 'I'), ('layer', 'B'), ('kind', 'H'), ('t', 'q'),
                                         ('dur', 'q'), ('tid', 'I'), ('a', 'Q'), ('b', 'Q'),
                                         ('c', 'Q'), ('tgid', 'I'), ('comm', 'I'), ('ident', 'B'))}

        def add(layer, kind, t, dur, a=0, b=0, c=0):
            for name, value in (('win', wid), ('layer', layer), ('kind', kind), ('t', t),
                                ('dur', dur), ('tid', 0), ('a', a), ('b', b), ('c', c),
                                ('tgid', 0), ('comm', 0), ('ident', 0)):
                cols[name].append(value)
        for i, off in enumerate((10, 26, 42)):
            add(0, 1, base + off * MS, 0, a=7, b=wid * 10 + i, c=0)
        add(1, 5, base + 12 * MS, ring_ns, a=1, b=0, c=(100 << 32) | 79)
        if with_summary:
            add(1, 6, base + 60 * MS, 0, a=79, b=1000, c=3_000_000)
        order = sorted(range(len(cols['t'])), key=cols['t'].__getitem__)
        cols = {n: array(a.typecode, [a[i] for i in order]) for n, a in cols.items()}
        n_gpud = sum(1 for x in cols['layer'] if x == 1)
        st = (states or {}).get(wid, {})
        rows = [(wid, 'core', base, base + 125 * MS, 3, 3, 0, 0, 4, 0, 0, 0, st.get('core', 'complete')),
                (wid, 'gpud', base, base + 125 * MS, n_gpud, n_gpud, 0, 0, 1, 0, 0, 0, st.get('gpud', 'complete')),
                (wid, 'comp', base, base + 125 * MS, 0, 0, 0, 0, 1, 0, 0, 0, 'complete')]
        writer.add_window((0, wid), cols, rows)
    meta = dict(run='synthetic', session_id=session_id,
                bundle=dict(kernel='k', frontend='f', kernel_commit='a' * 40, frontend_commit='b' * 40),
                capability=dict(pf_targets=None, layers={}))
    return writer.finalize(meta, KINDS, [''])


@unittest.skipUnless(os.path.isdir(TMP), f'{TMP} missing')
class SyntheticStore(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.dir = tempfile.mkdtemp(dir=TMP, prefix='frames-test-')
        cls.path = synthetic_store(cls.dir, 'after', with_summary=True)
        cls.other = synthetic_store(cls.dir, 'before', ring_ns=1 * MS)

    @classmethod
    def tearDownClass(cls):
        shutil.rmtree(cls.dir, ignore_errors=True)

    def test_frames_and_layer_union(self):
        r = F.compute(self.path, max_windows=0)
        self.assertEqual(r['boundary']['source'], 'core_virtio_flush')
        self.assertEqual(len(r['frames']), 4)           # two frames in each of two windows
        first = r['frames'][0]
        self.assertEqual(first['scanout_ms'], 16.0)
        self.assertEqual(first['layers']['wall_union_ms']['gpud'], 2.0)
        self.assertIsNone(r['frames'][1]['layers']['wall_union_ms']['gpud'])
        self.assertEqual(first['coverage'], dict(core=1.0, gpud=1.0, comp=1.0))
        self.assertFalse(first['partial'])
        self.assertIsNone(first['layers']['target'])
        self.assertEqual(r['layer_summary']['gpud']['n'], 2)
        self.assertNotIn('tgt_cpu', r['layer_summary'])

    def test_window_stride(self):
        r = F.compute(self.path, max_windows=1)
        self.assertEqual(r['windows_analysed'], 1)
        self.assertEqual(len(r['frames']), 2)
        self.assertEqual(sum(1 for w in r['windows'] if w['analysed']), 1)

    def test_window_range(self):
        r = F.compute(self.path, win_lo=11, win_hi=11, max_windows=0)
        self.assertEqual({f['window'] for f in r['frames']}, {11})

    def test_kind_filter_removes_records_before_analysis(self):
        keys = {'core:DRM_RESOURCE_FLUSH'}
        r = F.compute(self.path, max_windows=0, kinds=keys)
        self.assertEqual(len(r['frames']), 4)
        self.assertIsNone(r['frames'][0]['layers']['wall_union_ms']['gpud'])

    def test_svg_is_well_formed_and_marks_unrecorded_columns(self):
        r = F.compute(self.path, max_windows=0)
        text = F.render_svg(r)
        root = ET.fromstring(text)
        self.assertTrue(root.tag.endswith('svg'))
        self.assertIn('not recorded: no core-profiled target thread', text)
        self.assertIn('core_virtio_flush', text)

    def test_write_outputs_and_text_table(self):
        out = os.path.join(self.dir, 'out')
        r = F.compute(self.path, max_windows=0)
        names = F.write_outputs(r, out)
        self.assertEqual(names, ['frames.svg', 'frames.json', 'frames.txt'])
        table = open(os.path.join(out, 'frames.txt')).read()
        self.assertIn('Per-frame layer breakdown', table)
        self.assertIn('Layer summary over frames', table)
        with open(os.path.join(out, 'frames.json')) as f:
            self.assertEqual(len(json.load(f)['frames']), 4)

    def test_kind_counts_and_ring_costs(self):
        counts = F.kind_counts(F.Source(self.path))
        self.assertEqual(counts['core:DRM_RESOURCE_FLUSH'], 6)
        self.assertEqual(counts['gpud:VIRGL_RING_CMD'], 2)
        ring = F.ring_costs(self.path)
        # opcode 79: two recorded commands of 2 ms plus 2 x 1000 summarized commands of 3 ms total
        self.assertEqual(ring['cmd']['79'], [2002, 2 * 2 * MS + 6_000_000, 2, 2000, 4 * MS])
        self.assertEqual(ring['kinds'], {'VIRGL_RING_CMD': 2, 'VIRGL_RING_CMD_SUMMARY': 2})

    def test_comparability_and_columns(self):
        a, b = F.Source(self.other), F.Source(self.path)
        ca, cb = F.kind_counts(a), F.kind_counts(b)
        common, excluded = C.kind_comparability(a, ca, b, cb)
        self.assertNotIn('gpud:VIRGL_RING_CMD_SUMMARY', common)
        self.assertIn('gpud:VIRGL_RING_CMD', common)
        (row,) = excluded
        self.assertEqual(row['key'], 'gpud:VIRGL_RING_CMD_SUMMARY')
        self.assertEqual(row['before'], 'in schema, no records (gated or idle)')
        self.assertEqual(row['after'], '2 records')
        status = C.column_status([n for n, _ in pa.LAYER_COLUMNS], common, excluded)
        self.assertEqual(status['gpud']['status'], 'partial')
        self.assertEqual(status['gpud']['excluded'], ['gpud:VIRGL_RING_CMD_SUMMARY'])
        self.assertEqual(status['frame']['status'], 'ok')
        self.assertEqual(status['transport']['status'], 'not recorded')   # no transport kind anywhere

    def test_compare_end_to_end(self):
        out = os.path.join(self.dir, 'cmp')
        result, files = C.compare(self.other, self.path, out, 'before', max_windows=0, cache_dir=None)
        self.assertEqual(files, ['compare-before.json', 'compare-before.txt', 'compare-before.svg'])
        gpud = next(r for r in result['layers'] if r['column'] == 'gpud')
        self.assertEqual(gpud['status'], 'partial')
        self.assertAlmostEqual(gpud['before']['mean'], 0.5)
        self.assertAlmostEqual(gpud['after']['mean'], 1.0)
        self.assertEqual(result['common_kinds'], 2)
        op = next(r for r in result['ring']['rows'] if r['table'] == 'cmd' and r['opcode'] == 79)
        self.assertEqual(op['before']['count'], 2)
        self.assertEqual(op['after']['count'], 2002)
        self.assertEqual(op['name'], 'vkUpdateDescriptorSets')
        ET.fromstring(open(os.path.join(out, 'compare-before.svg')).read())
        text = open(os.path.join(out, 'compare-before.txt')).read()
        self.assertIn('excluded gpud:VIRGL_RING_CMD_SUMMARY', text)
        self.assertIn('vkUpdateDescriptorSets (79)', text)
        # the frame tables of both sides are cached and reused on a second run
        again, _ = C.compare(self.other, self.path, out, 'before', max_windows=0, cache_dir=None)
        self.assertEqual(again['layers'], result['layers'])

    def test_layer_compare_flags_capability_gap_instead_of_growth(self):
        def frames(gpu):
            return dict(frames=[dict(scanout_ms=16.0, layers=dict(target=None, wall_union_ms=dict(
                guest_submit=1.0, transport=1.0, core_device=1.0, gpud=1.0 + i, radv_cpu=1.0,
                gpu=g, gpu_busy_observed=g, waits_paging=1.0, present=None)))
                for i, g in enumerate(gpu)])
        before = frames([None] * 20)
        after = frames([2.0] * 20)
        status = {n: dict(status='ok', excluded=[]) for n, _ in pa.LAYER_COLUMNS}
        rows = {r['column']: r for r in C.layer_compare(before, after, status)}
        self.assertEqual(rows['gpu']['status'], 'not comparable')
        self.assertFalse(rows['gpu']['grown'])
        self.assertFalse(rows['submit']['grown'])


# ------------------------------------------------------------ real stores (kvmhost)

@unittest.skipUnless(os.path.isdir(S6837), 'needs the ingested s6837 store (kvmhost)')
class RealStore(unittest.TestCase):
    out = None

    @classmethod
    def setUpClass(cls):
        os.makedirs(TMP, exist_ok=True)
        cls.out = tempfile.mkdtemp(dir=TMP, prefix='frames-real-')
        cls.result = F.compute(S6837, max_windows=0)

    @classmethod
    def tearDownClass(cls):
        shutil.rmtree(cls.out, ignore_errors=True)

    def test_s6837_frames(self):
        r = self.result
        self.assertEqual(r['boundary']['source'], 'core_virtio_flush')
        self.assertEqual(r['windows_total'], 105)
        self.assertEqual(len(r['frames']), 288)
        stats = r['layer_summary']
        for col in ('frame', 'submit', 'transport', 'core_dev', 'gpud', 'radv_cpu', 'gpu'):
            self.assertIn(col, stats)
        # frontend pf95 build with pf_targets=Borderlands4.exe: no target data, never 0.000
        for col in F.TARGET_COLUMNS:
            self.assertNotIn(col, stats)
        self.assertTrue(all(f['layers']['target'] is None for f in r['frames']))
        self.assertAlmostEqual(stats['frame']['p50_ms'], 16.7, delta=0.2)

    def test_s6837_outputs(self):
        names = F.write_outputs(self.result, self.out)
        ET.fromstring(open(os.path.join(self.out, 'frames.svg')).read())
        self.assertEqual(names, ['frames.svg', 'frames.json', 'frames.txt'])
        table = open(os.path.join(self.out, 'frames.txt')).read()
        self.assertIn('core_virtio_flush', table)
        # no target column cell prints 0.000
        for line in table.splitlines():
            parts = line.split()
            if len(parts) > 6 and '/' in parts[0] and parts[0].replace('/', '').isdigit():
                self.assertEqual(parts[2:6], ['-', '-', '-', '-'])

    def test_run_entry_point(self):
        from pfview import viewspec
        spec = viewspec.load(dict(sessions=[dict(run='collect-pf95b-20261214T222032Z',
                                                 session_id='b3-p6837-2805240')],
                                  panels=['frames'], options=dict(frames=dict(max_windows=10))))
        names = F.run(spec, ROOT, os.path.join(self.out, 'run'))
        self.assertEqual(names[0], 'frames.svg')
        self.assertTrue(os.path.getsize(os.path.join(self.out, 'run', 'frames.svg')) > 1000)


@unittest.skipUnless(os.path.isdir(S6837) and os.path.isdir(PF7), 'needs the s6837 and pf7 stores')
class RealCompare(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        os.makedirs(TMP, exist_ok=True)
        cls.out = tempfile.mkdtemp(dir=TMP, prefix='compare-real-')
        cls.result, cls.files = C.compare(PF7, S6837, cls.out, 'b0-p102-2588072', max_windows=30,
                                          cache_dir=os.path.join(ROOT, 'cache'))

    @classmethod
    def tearDownClass(cls):
        shutil.rmtree(cls.out, ignore_errors=True)

    def row(self, column):
        return next(r for r in self.result['layers'] if r['column'] == column)

    def test_gpud_is_the_grown_layer(self):
        grown = self.result['grown_layers']
        self.assertEqual(grown[0], 'gpud')
        gpud = self.row('gpud')
        self.assertGreater(gpud['ratio'], 1.5)
        self.assertGreater(gpud['share_after'], gpud['share_before'])
        top = [s for s in self.result['spans'] if s['layer'] == 'gpud'][0]
        self.assertEqual(top['label'], 'virgl.ring_batch')

    def test_only_common_kinds_are_compared(self):
        keys = {e['key'] for e in self.result['excluded_kinds']}
        self.assertIn('gpud:VIRGL_RING_CMD_SUMMARY', keys)      # new in the after build
        self.assertIn('core:SYS_CALL', keys)                    # recorded at pf7 only
        self.assertEqual(self.row('tgt_cpu')['status'], 'not recorded')
        self.assertIsNone(self.row('tgt_cpu')['after'])
        self.assertEqual(self.row('gpud')['status'], 'partial')
        self.assertIn('gpud:VIRGL_RING_CMD_SUMMARY', self.row('gpud')['excluded'])
        self.assertEqual(self.row('gpu')['status'], 'not comparable')
        self.assertNotIn('gpu', self.result['grown_layers'])

    def test_venus_ring_per_command_cost(self):
        ring = self.result['ring']
        self.assertIn('VIRGL_RING_CMD_SUMMARY', ring['kinds_after'])
        self.assertNotIn('VIRGL_RING_CMD_SUMMARY', ring['kinds_before'])
        op = next(r for r in ring['rows'] if r['table'] == 'cmd' and r['opcode'] == 79)
        self.assertEqual(op['name'], 'vkUpdateDescriptorSets')
        self.assertEqual(op['before']['count'], 174042)
        self.assertEqual(op['after']['count'], 15949 + 153799)
        self.assertGreater(op['after']['mean_ns'], 10 * op['before']['mean_ns'])

    def test_code_list_from_cache(self):
        if self.result['code_list'] is None:
            self.skipTest('code list cache not installed (python3 -m pfview.compare codelist)')
        per = self.result['code_list']['layers']['gpud']['frontend']
        self.assertGreater(len(per['commits']), 10)
        self.assertTrue(any('db8d767' in c for c in per['commits']))   # Venus linear alias, pf10
        text = open(os.path.join(self.out, 'compare-b0-p102-2588072.txt')).read()
        self.assertIn('-- gpud (grown) --', text)
        self.assertIn('git log --oneline b614eea391e7db34af28b392cfc23b5efebc2190..', text)


@unittest.skipUnless(os.path.isdir(TMP), f'{TMP} missing')
class CompareDefects(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.dir = tempfile.mkdtemp(dir=TMP, prefix='frames-defects-')
        cls.path = synthetic_store(cls.dir, 'mixed', states={11: {'core': 'partial-lap', 'gpud': 'partial-lap'}})
        cls.clean = synthetic_store(cls.dir, 'clean')

    @classmethod
    def tearDownClass(cls):
        shutil.rmtree(cls.dir, ignore_errors=True)

    def test_kind_filter_does_not_make_complete_windows_partial(self):
        r = F.compute(self.clean, max_windows=0, kinds={'core:DRM_RESOURCE_FLUSH'})
        self.assertEqual(len(r['frames']), 4)
        for f in r['frames']:
            self.assertFalse(f['partial'])
            self.assertTrue(f['delivery']['core']['complete'])
            self.assertEqual((f['delivery']['core']['received'], f['delivery']['core']['declared']), (3, 3))

    def test_partial_comes_from_the_window_row_state(self):
        r = F.compute(self.path, max_windows=0, kinds={'core:DRM_RESOURCE_FLUSH'})
        by_win = {}
        for f in r['frames']:
            by_win.setdefault(f['window'], set()).add(f['partial'])
        self.assertEqual(by_win, {10: {False}, 11: {True}})
        f11 = next(f for f in r['frames'] if f['window'] == 11)
        self.assertFalse(f11['delivery']['core']['complete'])

    def test_complete_only_excludes_non_complete_windows(self):
        src = F.Source(self.path)
        self.assertEqual(F.candidate_windows(src), [10, 11])
        self.assertEqual(F.candidate_windows(src, complete_only=True), [10])
        r = F.compute(self.path, max_windows=0, complete_only=True)
        self.assertEqual({f['window'] for f in r['frames']}, {10})
        self.assertEqual(r['windows_candidate'], 1)

    def test_ring_costs_cover_only_complete_gpud_windows(self):
        src = F.Source(self.path)
        wids = C.gpud_window_ids(src)
        self.assertEqual(wids, [10])
        self.assertEqual(F.ring_costs(self.path)['cmd']['79'][0], 2)          # both windows
        self.assertEqual(F.ring_costs(self.path, wids)['cmd']['79'][0], 1)    # the complete one
        ring = C.ring_compare(self.path, self.clean, wids, [10, 11])
        op = next(r for r in ring['rows'] if r['table'] == 'cmd' and r['opcode'] == 79)
        self.assertEqual(op['after']['count'], 1)
        self.assertEqual(op['before']['count'], 2)
        self.assertAlmostEqual(op['after']['per_window_ms'], 2.0)             # 2 ms over 1 window, not over 2

    def test_worst_window_state_by_severity(self):
        self.assertEqual(F.worst_state(['complete', 'complete']), 'complete')
        self.assertEqual(F.worst_state(['partial-unexplained', 'partial-lap']), 'partial-unexplained')
        self.assertEqual(F.worst_state(['partial-lap', 'partial-unexplained']), 'partial-unexplained')
        self.assertEqual(F.worst_state(['partial-live', 'partial-lap']), 'partial-live')

    def test_cache_key_follows_the_store(self):
        k1 = C._key(self.clean, 0, None)
        self.assertEqual(k1, C._key(self.clean, 0, None))
        meta = os.path.join(self.clean, 'meta.json')
        st = os.stat(meta)
        os.utime(meta, ns=(st.st_atime_ns, st.st_mtime_ns + 5_000_000_000))
        self.assertNotEqual(k1, C._key(self.clean, 0, None))


if __name__ == '__main__':
    unittest.main()
