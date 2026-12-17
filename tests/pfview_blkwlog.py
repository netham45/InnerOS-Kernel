#!/usr/bin/env python3
"""Tests for the host write log (`ps5: blk wlog`): core/dev/dev_blk_file.c file_wlog_* (the encoder) against ps5/pf/pfview/blkwlog.py (the decoder).

The real C encoder is exercised through the core/dev host test (DEV_BLK_HOSTLOG_DUMP): it runs batched hole fills, an overwrite, a failed write and an fsync against the file
backend and dumps the lines it printed and the calls it made.  The tests here decode those lines, check every call, re-encode them (the Python encoder must reproduce the
C text byte for byte), count sequence gaps and join host-error blocks with their write history.

    python3 tests/pfview_blkwlog.py          (builds the core/dev host test with cc; BLK_HOST_BIN=<path> uses a prebuilt dev_blk_host)
"""
import os
import random
import subprocess
import sys
import tempfile
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.abspath(os.path.join(HERE, '..'))
sys.path.insert(0, os.path.join(ROOT, 'ps5', 'pf'))

from pfview import blkwlog as W              # noqa: E402
from pfview import families as FAM           # noqa: E402
from pfview import text as T                 # noqa: E402

PRE = 'ps5wl-compositor: [../../../compositor/src/session_ps5.c:158] guest-console: '
STUB = '#include <stdarg.h>\n#include <stdio.h>\n#include <stddef.h>\n__attribute__((visibility("hidden"))) int host_snprintf(char *b, size_t n, const char *f, ...) ' \
       '{ va_list ap; va_start(ap, f); int r = vsnprintf(b, n, f, ap); va_end(ap); return r; }\n'


def build_host_test(out):
    """The core/dev host test as core/dev/test/run.sh builds it (default build); a stub for host_snprintf when the linked core/dev sources need it (core/host provides it in the blob)."""
    srcs = [os.path.join(ROOT, 'core/host/host_ft.c')] + sorted(
        os.path.join(ROOT, 'core/dev', f) for f in os.listdir(os.path.join(ROOT, 'core/dev')) if f.startswith('dev_') and f.endswith('.c')) + [
        os.path.join(ROOT, 'core/host/host_mw.c'), os.path.join(ROOT, 'core/dev/test/dev_blk_host.c')]
    cmd = ['cc', '-std=gnu11', '-O1', '-g', '-w', '-DLKL_DEV_TEST'] + ['-I' + os.path.join(ROOT, d) for d in (
        'core/include', 'core/host', 'core/dev', 'core/bridge', 'kernel/arch/lkl/include')] + srcs
    tail = ['-lpthread', '-o', out]
    if subprocess.run(cmd + tail, capture_output=True).returncode == 0:
        return
    stub = out + '-stub.c'
    with open(stub, 'w') as f:
        f.write(STUB)
    subprocess.run(cmd + [stub] + tail, check=True, capture_output=True)


def run_dump(binary):
    with tempfile.TemporaryDirectory() as d:
        dump = os.path.join(d, 'dump.txt')
        env = dict(os.environ, DEV_BLK_HOSTLOG_DUMP=dump)
        r = subprocess.run([binary], env=env, capture_output=True, text=True, timeout=120)
        assert r.returncode == 0, r.stdout + r.stderr
        with open(dump) as f:
            lines = f.read().splitlines()
    wlog = [l for l in lines if l.startswith('ps5: blk wlog ')]
    calls = []
    for l in lines:
        if l.startswith('call '):
            kv = dict(x.split('=') for x in l.split()[1:])
            calls.append(kv)
    return wlog, calls


class CEncoder(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        binary = os.environ.get('BLK_HOST_BIN')
        if not binary:
            cls.tmp = tempfile.mkdtemp()
            binary = os.path.join(cls.tmp, 'dev_blk_host')
            build_host_test(binary)
        cls.lines, cls.calls = run_dump(binary)

    def test_every_call_decodes(self):
        recs = []
        for l in self.lines:
            self.assertLessEqual(len(l) + 1, 199)
            disk, seq, ms, rs = W.decode_line(l)
            self.assertEqual(rs[0].ms, ms)
            recs += rs
        self.assertEqual(len(recs), len(self.calls))
        self.assertGreaterEqual(len(recs), 10)
        for r, c in zip(recs, self.calls):
            self.assertEqual((r.seq, r.disk, 'write' if r.op == 'w' else 'fsync', r.part, r.blk, r.cnt, int(r.hole), r.err, r.ms),
                             (int(c['seq']), c['d'], c['op'], int(c['part']), int(c['blk']), int(c['cnt']), int(c['hole']), int(c['err']), int(c['ms'])))
        # the run: one four-block hole fill, one four-block overwrite, hole run 7..11, then single-block holes: the shape the C test dumps
        self.assertEqual([(r.op, r.blk, r.cnt, r.hole, r.err) for r in recs[:5]],
                         [('w', 0, 4, True, 0), ('w', 0, 4, False, 0), ('w', 7, 5, True, 0), ('w', 4, 1, True, 0), ('w', 5, 1, True, 0)])
        self.assertTrue(any(r.err == 28 and r.hole for r in recs))
        self.assertEqual(recs[-1].op, 'f')

    def test_python_encoder_reproduces_the_c_text(self):
        for l in self.lines:
            disk, seq, ms, rs = W.decode_line(l)
            self.assertEqual(W.encode_line(disk, seq, rs), l)

    def test_c_lines_have_no_gap_until_one_is_dropped(self):
        log = W.BlkWriteLog()
        for i, l in enumerate(self.lines):
            log.feed(l, 1000 + i)
        s = log.summary()
        self.assertEqual(s['disks']['a']['gap_records'], 0)
        self.assertEqual(s['disks']['a']['records'], len(self.calls))
        if len(self.lines) >= 3:
            log2 = W.BlkWriteLog()
            lost = int(self.lines[1].split(' n=')[1].split()[0])
            for i, l in enumerate(self.lines):
                if i != 1:
                    log2.feed(l, 1000 + i)
            s2 = log2.summary()
            self.assertEqual(s2['disks']['a']['gap_records'], lost)


def rec(op, part, blk, cnt, hole=False, err=0, ms=0, seq=0, disk='a'):
    return W.Rec(disk, seq, ms, op, part, blk, cnt, hole, err)


class Codec(unittest.TestCase):
    def test_round_trip_random(self):
        rnd = random.Random(7)
        for _ in range(300):
            ms = rnd.randrange(0, 1 << 31)
            recs = []
            cur = ms
            for k in range(rnd.randrange(1, 33)):
                cur += rnd.choice([0, 0, 1, 3, 200, 70000])
                op = rnd.choice('wwwf')
                part = rnd.choice([0, 1, 14, 15, 16, 200, 5000])
                blk = rnd.randrange(0, 1 << 23) if op == 'w' else 0
                cnt = rnd.choice([1, 1, 1, 2, 3, 64, 1000]) if op == 'w' else 0
                recs.append(rec(op, part, blk, cnt, rnd.random() < 0.3, rnd.choice([0, 0, 0, 5, 28, 122]), cur % (1 << 32), 0))
            recs[0] = recs[0]._replace(ms=ms)
            line = W.encode_line('b', 4000000000, [r for r in recs])
            disk, seq, h, out = W.decode_line(line)
            self.assertEqual((disk, seq), ('b', 4000000000))
            self.assertEqual([(r.op, r.part, r.blk, r.cnt, r.hole, r.err, r.ms) for r in out],
                             [(r.op, r.part, r.blk, r.cnt, r.hole, r.err, r.ms) for r in recs])
            self.assertEqual([r.seq for r in out], [(4000000000 + i) % (1 << 32) for i in range(len(recs))])

    def test_malformed(self):
        for bad in ('ps5: blk wlog d=a s=1 t=1 n=2 AAAA', 'ps5: blk wlog d=a s=1 t=1 n=1 !!!!', 'ps5: blk hosterr d=a', 'ps5: blk wlog d=a s=1 t=1 n=0 AAAA'):
            with self.assertRaises(ValueError):
                W.decode_line(bad)


class Gaps(unittest.TestCase):
    def lines(self, seqs, n=3, start_ms=100):
        out = []
        for s in seqs:
            out.append(W.encode_line('a', s, [rec('w', 0, s + k, 1, False, 0, start_ms + s + k) for k in range(n)]))
        return out

    def test_gap_count_is_exact(self):
        log = W.BlkWriteLog()
        for i, l in enumerate(self.lines([0, 3, 9, 12, 15])):        # the line of records 6..8 is missing
            log.feed(l, 1000 + i)
        d = log.summary()['disks']['a']
        self.assertEqual((d['lines'], d['records'], d['gap_records'], d['gaps']), (5, 15, 3, [[6, 3]]))

    def test_out_of_order_and_duplicates(self):
        log = W.BlkWriteLog()
        ls = self.lines([0, 3, 6, 9])
        for i, l in enumerate([ls[2], ls[0], ls[1], ls[1], ls[3]]):
            log.feed(l, 1000 + i)
        s = log.summary()
        self.assertEqual(s['disks']['a']['gap_records'], 0)
        self.assertEqual(s['duplicate_lines'], 1)
        self.assertEqual([r.seq for r in log.records('a')], list(range(12)))

    def test_two_disks_are_independent(self):
        log = W.BlkWriteLog()
        for l in self.lines([0, 3]):
            log.feed(l, 1)
        log.feed(W.encode_line('b', 40, [rec('f', 0, 0, 0, False, 0, 5, disk='b')]), 2)
        d = log.summary()['disks']
        self.assertEqual((d['a']['gap_records'], d['b']['gap_records'], d['b']['first_seq']), (0, 0, 40))


class HosterrJoin(unittest.TestCase):
    """A `blk hosterr` / `blk hostprobe` line and the manager's `hosterr-map` line of one block are joined to that block's exact write history."""

    def test_join_through_the_text_parser(self):
        tp = T.TextParser(FAM.FamilyTable(), None)
        # part 3 block 5: hole fill (alone) at 1000 ms, an overwrite inside a 4 block run at 1500 ms, a failed write at 2500 ms; part 4 block 5 is another block
        calls = [
            (rec('w', 3, 5, 1, True, 0, 1000), 'hole fill'),
            (rec('w', 4, 5, 1, True, 0, 1100), 'other part'),
            (rec('w', 3, 2, 1, False, 0, 1200), 'other block'),
            (rec('f', 3, 0, 0, False, 0, 1400), ''),
            (rec('w', 3, 4, 4, False, 0, 1500), 'run 4..7'),
            (rec('f', 3, 0, 0, False, 0, 1900), ''),
            (rec('w', 3, 5, 1, False, 5, 2500), 'failed overwrite'),
        ]
        seq = 0
        t = 10_000
        for chunk in (calls[:3], calls[3:]):
            line = W.encode_line('a', seq, [c[0] for c in chunk])
            tp.feed_line('main', t, PRE + line)
            seq += len(chunk)
            t += 200
        tp.feed_line('main', 12_800, PRE + 'ps5: blk hosterr disk=vda n=1 part=3 op=read off=0x50000 len=0x1000 errno=5 blk=5 sector=392 bsector=384')
        tp.feed_line('main', 12_801, PRE + 'ps5: blk hostprobe disk=vda n=1 part=3 blk=5 off=0x50000 retry=e5 nb=-,-,e5,- row=1/7 rowerr=5 failparts=5+6')
        tp.feed_line('main', 12_802, PRE + 'ps5: blk hosterr disk=vda n=2 part=0 op=fsync off=- len=- errno=5 blk=- sector=- bsector=-')   # no block: ignored
        tp.wlog.note_line('hosterr-map disk=vda part=3 file=/d/root/set-0/part-3.img off=0x50000 blk=5 state=hole nb=-2:-,-1:-,+1:H,+2:H row=HHDHHHHH st_blocks=1 st_size=262144 seek_errno=0',
                          12_900_000_000, 'hosterr-map')
        tp.finish()
        self.assertEqual(tp.counts['blk_wlog_lines'], 2)
        self.assertFalse(tp.unmatched)
        s = tp.wlog.summary()
        import json
        self.assertEqual(json.loads(json.dumps(s)), s)                 # it lands in the store meta
        self.assertEqual(len(s['errors']), 1)
        e = s['errors'][0]
        self.assertEqual((e['disk'], e['part'], e['blk']), ('a', 3, 5))
        self.assertEqual(sorted(e['sources']), ['hosterr', 'hosterr-map', 'hostprobe'])
        self.assertEqual([(w['seq'], w['ms'], w['cnt'], w['blk0'], w['hole'], w['err']) for w in e['writes']],
                         [(0, 1000, 1, 5, True, 0), (4, 1500, 4, 4, False, 0), (6, 2500, 1, 5, False, 5)])
        self.assertEqual(e['map']['state'], 'hole')
        self.assertEqual(e['next_fsync'], None)                        # no fsync after the last write
        # the guest-time offset is anchored by the earliest line: the last write is about 1 s older than the error line's time
        self.assertTrue(all(w['age_ms'] is not None for w in e['writes']))
        text = '\n'.join(W.render(s))
        self.assertIn('part 3 block 5', text)
        self.assertIn('HOLE FILL', text)
        self.assertIn('FAILED errno 5', text)
        self.assertIn('overwrite (all blocks known allocated)', text)
        self.assertIn('manager map of the host file: state=hole', text)

    def test_block_never_written_in_the_log(self):
        log = W.BlkWriteLog()
        log.feed(W.encode_line('a', 0, [rec('w', 0, 1, 1, True, 0, 5)]), 100)
        log.feed(W.encode_line('a', 5, [rec('w', 0, 2, 1, True, 0, 9)]), 200)       # 4 records lost between the lines
        log.note('hosterr', 'a', 0, 77, 300)
        text = '\n'.join(W.render(log.summary()))
        self.assertIn('no write to this block in the log (4 records are missing from it)', text)

    def test_empty(self):
        self.assertEqual(W.render(W.BlkWriteLog().summary()), [])


if __name__ == '__main__':
    unittest.main()
