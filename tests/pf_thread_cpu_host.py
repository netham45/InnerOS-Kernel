#!/usr/bin/env python3
"""Focused PF per-thread CPU decoding and frame attribution tests."""
import importlib.util
from pathlib import Path
import sys
import unittest


ANALYZER = Path(__file__).resolve().parents[1] / 'ps5/pf/pf_analyze.py'
spec = importlib.util.spec_from_file_location('pf_analyze', ANALYZER)
pf = importlib.util.module_from_spec(spec)
sys.modules[spec.name] = pf
spec.loader.exec_module(pf)


class ThreadCPUFrameTests(unittest.TestCase):
    def test_roles_match_core_emitter_ids(self):
        header = (ANALYZER.parents[2] / 'core/include/lkl_pf.h').read_text()
        self.assertIn('LKL_PF_ROLE_GUEST_ENDPOINT = 256', header)
        self.assertIn('LKL_PF_NATIVE_GPU_WORKER = 257', header)
        self.assertEqual(set(range(256, 264)) - pf.THREAD_ROLES.keys(), set())

    def test_layer_tid_identity_and_frame_edge_estimates(self):
        rows = [
            pf.Record('comp', 'THR_CPU', 7, 0, 10_000_000, 42, 1, 4_000_000, 900),
            pf.Record('gpud', 'THR_CPU', 7, 0, 10_000_000, 42, 5, 6_000_000, 800),
            pf.Record('core', 'THR_CPU', 7, 0, 10_000_000, 42, 256, 2_000_000, 700),
            pf.Record('comp', 'THR_CPU', 7, 7_000_000, 7_000_000, 91, 2, 1_000_000, 0),
            pf.Record('core', 'THR_CPU', 7, 0, 10_000_000, 92, 256, pf.U64, 500),
        ]
        win = pf.Window(7, records=rows)
        index = pf.WindowIndex(win)
        frame = pf.Frame(7, 1, 5_000_000, 15_000_000, None)
        report = pf.host_frame(frame, index, ({}, {}, {}, {}), {})['reported_threads']
        self.assertEqual(set(report), {'comp:42', 'gpud:42', 'core:42'})
        self.assertEqual([report[f'{layer}:42']['cpu_ms'] for layer in ('comp', 'gpud', 'core')],
                         [2.0, 3.0, 1.0])
        self.assertEqual(report['core:42']['observed_ms'], 5.0)
        self.assertIn('estimated', report['comp:42']['basis'])

    def test_snapshot_capacity_and_missing_baseline_are_visible(self):
        rows = [
            pf.Record('core', 'THR_CPU_COVERAGE', 7, 0, 120_000_000,
                      0, 4100, 4101, (4 << 32) | 5),
            pf.Record('core', 'THR_CPU', 7, 0, 120_000_000,
                      86, 256, pf.U64, 600),
        ]
        coverage = pf.host_telemetry(rows)['endpoint_thread_cpu_coverage']
        self.assertEqual(coverage, dict(start_total=4100, end_total=4101,
                                        start_truncated=4, end_truncated=5,
                                        missing_start_baseline=1))

    def test_scored_window_requires_all_thread_cpu_sources(self):
        complete = {layer: {'mismatch': False} for layer in pf.LAYERS}
        self.assertTrue(pf.complete_layers(complete))
        self.assertFalse(pf.complete_layers({k: v for k, v in complete.items() if k != 'gpud'}))
        self.assertFalse(pf.complete_layers({**complete, 'core': {'mismatch': True}}))

    def test_scored_window_keeps_cpu_when_ordinary_events_are_dropped(self):
        quality = {layer: {'mismatch': False, 'dropped': 200_000} for layer in pf.LAYERS}
        self.assertTrue(pf.complete_layers(quality))
        records = [pf.Record(layer, 'THR_CPU', 9, 1_000_000, 2_000_000,
                             42, role, 700_000, 10_000_000)
                   for layer, role in (('core', 257), ('comp', 1), ('gpud', 8))]
        frame = pf.Frame(9, 1, 1_000_000, 2_000_000, None)
        measured = pf.host_frame(frame, pf.WindowIndex(pf.Window(9, records=records)),
                                 ({}, {}, {}, {}), {})['reported_threads']
        self.assertEqual({key: row['cpu_ms'] for key, row in measured.items()},
                         {'comp:42': 0.7, 'core:42': 0.7, 'gpud:42': 0.7})

    def test_self_reported_pc_samples_are_validated_without_duplicate_suppression(self):
        class Stub:
            def user_label(self, path, offset):
                return f'{path}+{offset:#x}'

        tgid, btid = 7, 5
        cpu = (3 + 1) << 8
        rows = [pf.Record('core', 'VMA', 1, 5, 5, tgid, 0x1000, 0x2000, 0),
                pf.Record('core', 'VMA_PATH', 1, 5, 5, tgid, 0x1000, 0x2000, 0x9)]
        for t in (100, 200):  # identical RIP+RSP twice: must both count
            rows.append(pf.Record('core', 'PC', 1, t, t, 42, 0x1234, 1 | 32 | cpu, btid << 32 | tgid))
            rows.append(pf.Record('core', 'PC_STATE', 1, t, t, 42, 0x7ff0, 50, 0))
        rows.append(pf.Record('core', 'PC', 1, 300, 300, 42, 0, 16, btid << 32 | tgid))  # invalid
        win = pf.Window(1, records=rows, paths={0x9: '/lib/libx.so'})
        index = pf.WindowIndex(win)
        frame = pf.Frame(1, 1, 0, 1000, None)
        threads = pf.guest_frame(index, frame, {}, {}, {'threads': {}}, Stub())
        row = threads[42]
        self.assertEqual(row['user_pc'], {'/lib/libx.so+0x234': 2})
        self.assertEqual(row['pc_quality']['validated_self_report'], 2)
        self.assertEqual(row['pc_quality']['excluded'], 1)

    def test_legacy_irq_inference_pc_still_deduplicates_unchanged_frames(self):
        class Stub:
            def user_label(self, path, offset):
                return f'{path}+{offset:#x}'

        c = 5 << 32 | 7
        rows = [pf.Record('core', 'VMA', 1, 5, 5, 7, 0x1000, 0x2000, 0),
                pf.Record('core', 'VMA_PATH', 1, 5, 5, 7, 0x1000, 0x2000, 0x9)]
        for t in (100, 200):  # same RIP and PC_STATE: the second is a repeated interrupt frame
            rows.append(pf.Record('core', 'PC', 1, t, t, 42, 0x1234, 0x13, c))
            rows.append(pf.Record('core', 'PC_STATE', 1, t, t, 42, 0x7ff0, 0x1234, 0x7ff0))
        win = pf.Window(1, records=rows, paths={0x9: '/lib/libx.so'})
        row = pf.guest_frame(pf.WindowIndex(win), pf.Frame(1, 1, 0, 1000, None),
                             {}, {}, {'threads': {}}, Stub())[42]
        self.assertEqual(row['user_pc'], {'/lib/libx.so+0x234': 1})
        self.assertEqual(row['pc_quality']['validated_irq_inference'], 1)
        self.assertEqual(row['pc_quality']['duplicate_frame'], 1)
    def test_streamed_core_batches_use_absolute_timestamps(self):
        import base64

        def varint(value):
            out = bytearray()
            while value >= 128:
                out.append((value & 127) | 128)
                value >>= 7
            out.append(value)
            return out

        rows = ((300, 20, 0x100, 42, 11, 12, 13),
                (100, 10, 0x104, 7, 21, 22, 23))
        packed = base64.b64encode(b''.join(
            varint(value) for row in rows for value in row)).decode()
        match = pf.PFB_BODY.fullmatch(f'w=7 n=2 abs {packed}')
        self.assertEqual(match.groups(), ('7', '2', 'abs', packed))
        decoded = pf.decode_packed('core', 7, 2, packed, 0,
                                   {0x100: 'PC', 0x104: 'PC_ENTRY'}, absolute=True)
        self.assertEqual([(row.t, row.end, row.kind) for row in decoded],
                         [(300, 320, 'PC'), (100, 110, 'PC_ENTRY')])
    def test_streaming_layers_before_window_headers_are_complete(self):
        import base64
        import tempfile

        names = {'core': {'PC'}, 'gpud': {'NET_CALL'}, 'comp': {'COMP_PRESENT'}}
        numbers = {'core': {0x100: 'PC'}, 'gpud': {2: 'NET_CALL'},
                   'comp': {3: 'COMP_PRESENT'}}
        core_packed = base64.b64encode(
            bytes((0x8c, 0x01, 10, 0x80, 0x02, 4, 1, 2, 3))).decode()
        fixture = (
            'pf gpud 2 w=7 t=120 d=10 tid=2 a=1 b=2 c=3\n'
            'pf comp 3 w=7 t=130 d=10 tid=3 a=1 b=2 c=3\n'
            f'pfb core w=7 n=1 abs {core_packed}\n'
            'pf comp win w=7 t0=100 t1=200 recs=1 dropped=0 stream=1 drop=-\n'
            'pf core win w=7 t0=100 t1=200 tsc0=100 tsc1=200 recs=1 dropped=0 stream=1 drop=-\n'
            'pf gpud win w=7 t0=100 t1=200 recs=1 dropped=0 stream=1 drop=-\n'
        )
        with tempfile.TemporaryDirectory(prefix='pf-stream-') as directory:
            path = Path(directory) / 'capture.log'
            path.write_text(fixture)
            windows, warnings = pf.read_run(path, names, numbers)
        self.assertFalse(warnings)
        win = windows[7]
        self.assertTrue(win.packed_core)
        pf.normalize_windows([win], warnings)
        quality = win.quality()
        self.assertTrue(pf.complete_layers(quality))
        self.assertTrue(all(row['stream'] == 1 and row['received'] == 1 and
                            row['dropped'] == 0 for row in quality.values()))
        self.assertEqual({row.kind for row in win.records},
                         {'PC', 'NET_CALL', 'COMP_PRESENT'})

    def test_headerless_absolute_core_chunks_survive_as_orphans(self):
        import base64
        import tempfile

        names = {'core': {'PC', 'THR'}, 'gpud': {'NET_CALL'}, 'comp': {'COMP_PRESENT'}}
        numbers = {'core': {0x100: 'PC', 0x001: 'THR'}, 'gpud': {2: 'NET_CALL'},
                   'comp': {3: 'COMP_PRESENT'}}
        core_packed = base64.b64encode(
            bytes((0x8c, 0x01, 10, 0x80, 0x02, 4, 1, 2, 3))).decode()
        fixture = (
            'pf gpud 2 w=7 t=120 d=10 tid=2 a=1 b=2 c=3\n'
            f'pfb core w=7 n=1 abs {core_packed}\n'
            'pfb core w=7 n=1 abs abc\n'
            f'pfb core w=8 n=1 {core_packed}\n'
            'pf gpud win w=7 t0=100 t1=200 recs=1 dropped=0 stream=1 drop=-\n'
        )
        with tempfile.TemporaryDirectory(prefix='pf-orphan-') as directory:
            path = Path(directory) / 'capture.log'
            path.write_text(fixture)
            windows, warnings = pf.read_run(path, names, numbers)
        self.assertEqual([(r.t, r.end, r.kind) for r in windows[7].orphans['core']],
                         [(140, 150, 'PC')])
        self.assertEqual(windows[7].records[0].layer, 'gpud')
        self.assertNotIn('core', windows[7].layer_headers)
        self.assertNotIn(8, windows)  # relative chunk without a header is not guessable
        self.assertEqual(warnings['core pfb without matching window header'], 3)
        self.assertEqual(warnings['invalid core pfb: invalid base64'], 1)
        pf.normalize_windows([windows[7]], warnings)
        lines = []
        pf.crash_report(windows, [7], out=lines.append)
        self.assertIn('NO HEADER received=1', '\n'.join(lines))





class FrameBoundaryLayerTests(unittest.TestCase):
    @staticmethod
    def index(records):
        from types import SimpleNamespace
        kind = {}
        for r in records:
            kind.setdefault(r.kind, []).append(r)
        header = dict(aligned_t0=0, aligned_t1=1000, retained_t1=1000)
        win = SimpleNamespace(id=7, core_bounds=(0, 1000), budget_end=1000,
                              layer_headers=dict(core=header, gpud=dict(header),
                                                 comp=dict(header)))
        return SimpleNamespace(win=win, kind=__import__('collections').defaultdict(list, kind))

    @staticmethod
    def rec(kind, t, a=0, b=0, c=0, tid=1):
        return pf.Record('core', kind, 7, t, t, tid, a, b, c)

    def test_flush_frames_link_scanout_by_wire_fence_and_never_mix_sources(self):
        index = self.index([
            self.rec('DRM_RESOURCE_FLUSH', 100, 578, 10, 0xa6d),
            self.rec('GPU_FRAME_MEMBER', 120, 0x181, 5, 0xa6d),
            self.rec('DRM_RESOURCE_FLUSH', 300, 597, 11, 0xa74),
            self.rec('GPU_FRAME_STAGE', 400, 0x181, 7),
            self.rec('GPU_FRAME_STAGE', 500, 0x182, 7)])
        frames = pf.sampled_frames(index, 'flush')
        self.assertEqual([(f.start, f.end, f.source) for f in frames],
                         [(100, 300, 'core_virtio_flush')])
        self.assertLess(frames[0].id, 0)  # unlinked closing flush: no scanout identity
        callback = pf.sampled_frames(index, 'callback')
        self.assertEqual([(f.start, f.end, f.id, f.source) for f in callback],
                         [(400, 500, 0x182, 'core_scanout_callback')])
        self.assertEqual(pf.choose_boundary([index], 'auto')[0], 'flush')
        self.assertEqual(pf.choose_boundary([index], 'callback')[0], 'callback')

    def test_atomic_needs_installed_framebuffer_and_missing_source_is_unavailable(self):
        index = self.index([
            self.rec('DRM_ATOMIC', 100, 0xaaaa), self.rec('DRM_ATOMIC_PLANE', 100, 0xaaaa, 32, 5),
            self.rec('DRM_ATOMIC', 200, 0xbbbb), self.rec('DRM_ATOMIC_PLANE', 200, 0xbbbb, 32, 0),
            self.rec('DRM_ATOMIC', 300, 0xcccc), self.rec('DRM_ATOMIC_PLANE', 300, 0xcccc, 32, 6)])
        self.assertEqual([(f.start, f.end) for f in pf.sampled_frames(index, 'atomic')],
                         [(100, 300)])
        empty = self.index([self.rec('DRM_RESOURCE_FLUSH', 100, 1, 1, 1)])
        self.assertEqual(pf.choose_boundary([empty], 'auto')[0], None)

    def test_core_loss_limits_boundaries_but_other_layer_loss_only_lowers_coverage(self):
        index = self.index([self.rec('DRM_RESOURCE_FLUSH', t, 1, t, t) for t in (100, 300, 700)])
        index.win.layer_headers['gpud']['retained_t1'] = 150
        self.assertEqual(len(pf.sampled_frames(index, 'flush')), 2)
        index.win.layer_headers['core']['retained_t1'] = 400
        self.assertEqual(len(pf.sampled_frames(index, 'flush')), 1)

    def test_layer_union_does_not_double_count_and_unobserved_is_none(self):
        ms_ = pf.NS_MS
        frame = pf.Frame(7, 1, 0, 100 * ms_, None)
        spans = [pf.Span('core.inbox', 0, 60 * ms_, 's'),
                 pf.Span('core.irq_notify', 40 * ms_, 80 * ms_, 's'),
                 pf.Span('gpud.vtest_dispatch', 10 * ms_, 20 * ms_, 's'),
                 pf.Span('radv.gpu', 50 * ms_, 500 * ms_, 's')]
        ms = pf.layer_spans_ms(spans, frame)
        self.assertEqual((ms['transport'], ms['gpud'], ms['gpu']), (80.0, 10.0, 50.0))
        self.assertIsNone(ms['waits_paging'])

    def test_target_layer_splits_cpu_by_pc_share_only_with_pc_samples(self):
        guest = {1: dict(tgid=9, comm='game', host_cpu=dict(on_cpu_ms=10.0),
                         user_pc={'/x/libvkd3d-proton.so+0x1': 3, '/x/game.exe+0x2': 1}),
                 2: dict(tgid=9, comm='vkd3d_queue', host_cpu=dict(on_cpu_ms=2.0)),
                 3: dict(tgid=9, comm='other', host_cpu=dict(on_cpu_ms=4.0)),
                 4: dict(tgid=8, comm='kwin', host_cpu=dict(on_cpu_ms=99.0))}
        row = pf.game_layer(guest, {9})
        self.assertEqual((row['cpu_ms'], row['vkd3d_ms'], row['unsplit_ms']), (16.0, 9.5, 4.0))
        self.assertEqual(pf.game_layer({3: guest[3]}, {9})['vkd3d_ms'], None)
        self.assertIsNone(pf.game_layer(guest, set()))

    def test_gpud_lock_summary_is_a_window_total_and_packed_frontend_lines_decode(self):
        import base64
        rows = [(1_000, 5, 0x1026, 3, (4 << 32) | 9, 700, 900),
                (2_000, 7, 0x1000, 11, 1, 2, 3)]
        data = b''
        for row in rows:
            for word in row:
                while word >= 0x80:
                    data += bytes([(word & 0x7f) | 0x80])
                    word >>= 7
                data += bytes([word])
        kinds = {0x1026: 'GPUD_LOCK_SUMMARY', 0x1000: 'GPUD_VTEST_READ'}
        got = pf.decode_packed('gpud', 5, 2, base64.b64encode(data).decode(), 0, kinds, True)
        self.assertEqual([(r.kind, r.t, r.end, r.tid) for r in got],
                         [('GPUD_LOCK_SUMMARY', 1_000, 1_005, 3), ('GPUD_VTEST_READ', 2_000, 2_007, 11)])
        summary = pf.virgl_window_summaries(got)
        self.assertEqual(summary['gpud_locks'],
                         {'4:9': dict(acquisitions=3, wait_ns=700, hold_ns=900)})


class NetworkPFTests(unittest.TestCase):
    def test_net_call_token_queue_poll_irq_and_disk_breakdown(self):
        def row(kind, start, end, tid=42, a=0, b=0, c=0):
            return pf.Record('core', kind, 7, start, end, tid, a, b, c)

        records = [
            row('NET_CALL', 100, 200, a=3, b=10, c=20),
            row('TOKEN_SPAN', 100, 125),
            row('NET_QUEUE', 100, 140),
            row('NET_EXEC', 140, 180),
            row('NET_POLL', 130, 130, c=1 << 32),
            row('IRQ_DEFER', 130, 145, a=1),
            row('IRQ_DEFER', 210, 245, a=1),
            row('MEM_BLK_QUEUE', 110, 110, a=9),
            row('MEM_BLK_COMPLETE', 160, 160, a=9),
        ]
        report = pf.net_report([pf.Window(7, records=records, layer_headers={'core': {'t0': 0, 't1': pf.NS_S}})])
        self.assertEqual(report['calls'][10], dict(count=1, p50_ns=100, p99_ns=100))
        self.assertEqual(report['token_held_share'], .25)
        self.assertEqual((report['queue_p99_ns'], report['exec_p99_ns']), (40, 40))
        self.assertEqual(report['poll_cache_hit_ratio'], 1)
        self.assertEqual(report['irq_defer_inside_p99_ns'], {1: 15})
        self.assertEqual(report['irq_defer_outside_p99_ns'], {1: 35})
        self.assertEqual(report['seconds'][0], dict(socket_bytes=20, blk_requests=1, blk_latency_ns=50))

if __name__ == '__main__':
    unittest.main()
