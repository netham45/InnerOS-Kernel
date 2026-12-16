#!/usr/bin/env python3
"""Host test for the packed `pf core thrb` thread table of core/target/ps5/ps5_pf.c.

The real encoder (pf_thr_begin/plan/emit and the slot table) is compiled and
driven through windows of thread tuples; the lines it prints are decoded with
pf_analyze.ThrChain and must rebuild every window's table exactly.
"""
import base64
from pathlib import Path
import random
import re
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'ps5/pf'))
import pf_analyze as pa  # noqa: E402

REC = (ROOT / 'core/target/ps5/ps5_pf.c').read_text()


def block(source, start_pat, end_pat):
    start = re.search(start_pat, source, re.M).start()
    return source[start:source.index(end_pat, start)]


def function(source, name):
    start = re.search(r'(?m)^(?:static (?:inline )?)?[a-z_ 0-9*]+\n?' + name + r'\(', source).start()
    opening = source.index('{', start)
    depth = 0
    for pos in range(opening, len(source)):
        if source[pos] == '{':
            depth += 1
        elif source[pos] == '}':
            depth -= 1
            if not depth:
                return source[start:pos + 1]
    raise AssertionError(f'unterminated {name}')


FIXTURE = r'''
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define LU(x) ((unsigned long long)(x))
#define lkl_host_memset memset
#define lkl_host_memcpy memcpy
#define host_snprintf snprintf
#define PF_LINE_BARE 960u
#define PF_LINE_SIZE (PF_LINE_BARE + 3u)
#define PF_PACK_RAW ((PF_LINE_BARE - 40u) / 4u * 3u)
static struct { unsigned char packed[PF_PACK_RAW]; char line[PF_LINE_SIZE]; } dump;
''' + function(REC, 'pf_vlen') + '\n' + function(REC, 'pf_put_varint') + '\n' + \
    function(REC, 'pf_base64') + '\n' + \
    block(REC, r'^#define PF_THR_COMM', 'static void\npf_tid_tuple') + \
    block(REC, r'^/\* Thread identities ride', 'static int\npf_thr_src_dump') + r'''
static struct pf_thr_tuple tuples[4096];
static unsigned ntuples, fail_at, written;

static int src(unsigned i, struct pf_thr_tuple *t) { *t = tuples[i]; return 1; }
static int writer(void *ctx, unsigned n)
{
    (void)ctx;
    if (n > PF_LINE_BARE + 2) { puts("OVERLONG"); exit(3); }
    if (fail_at && ++written == fail_at)
        return 0;
    fwrite(dump.line + 1, 1, n - 2, stdout);
    putchar('\n');
    return 1;
}

/* stdin: "win <w> <n> <cap> <failat>" then n lines "<gtid> <btid> <tgid> <comm hex>" */
int main(void)
{
    unsigned long long w;
    unsigned n, cap, fail;

    pf_thr_reset();
    while (scanf(" win %llu %u %u %u", &w, &n, &cap, &fail) == 4) {
        for (unsigned i = 0; i < n; ++i) {
            char hex[64];
            struct pf_thr_tuple *t = &tuples[i];
            unsigned long g, b, p;

            if (scanf("%lu %lu %lu %63s", &g, &b, &p, hex) != 4)
                return 2;
            t->gtid = (uint32_t)g; t->btid = (uint32_t)b; t->tgid = (uint32_t)p;
            t->clen = (unsigned)strlen(hex) / 2;
            for (unsigned k = 0; k < t->clen; ++k) {
                unsigned v;
                sscanf(hex + 2 * k, "%2x", &v);
                t->comm[k] = (unsigned char)v;
            }
        }
        ntuples = n;
        written = 0;
        fail_at = fail;
        pf_thr_begin(w);
        unsigned need = pf_thr_plan(src, n);
        unsigned lines = cap && cap < need ? cap : need;
        int full = (int)thr.full;
        printf("# w=%llu full=%d need=%u lines=%u\n", w, full, need, lines);
        int ok = pf_thr_emit(src, n, lines, w, writer, NULL);
        printf("# ok=%d synced=%u\n", ok, thr.synced);
    }
    return 0;
}
'''


class Harness:
    exe = None

    @classmethod
    def build(cls, tmp):
        src = Path(tmp) / 'thr.c'
        cls.exe = Path(tmp) / 'thr'
        src.write_text(FIXTURE)
        subprocess.run(['cc', '-std=gnu11', '-Wall', '-Wextra', '-Werror', '-Wno-unused-function',
                        '-Wno-unused-variable', '-fsanitize=address,undefined', str(src), '-o', str(cls.exe)],
                       check=True)

    @classmethod
    def run(cls, windows):
        """windows: [(w, table {key: (g, b, t, raw comm)}, cap, failat)] -> [(meta, [lines])]"""
        script = []
        for w, table, cap, fail in windows:
            script.append(f'win {w} {len(table)} {cap} {fail}')
            for g, b, t, comm in table:
                script.append(f'{g} {b} {t} {comm.hex()}')
        out = subprocess.run([str(cls.exe)], input='\n'.join(script) + '\n', text=True,
                             capture_output=True, check=True).stdout
        res = []
        for line in out.splitlines():
            if line.startswith('# w='):
                res.append([dict(kv.split('=') for kv in line[2:].split()), [], None])
            elif line.startswith('# ok='):
                res[-1][2] = dict(kv.split('=') for kv in line[2:].split())
            else:
                res[-1][1].append(line)
        return res


def expect(table):
    return {pa.thr_key(g, b): (g, b, t, pa.escape_comm(c)) for g, b, t, c in table}


def line_body(line):
    assert line.startswith('pf core thrb ')
    return line[len('pf core thrb '):]


class ThrPack(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls._tmp = tempfile.TemporaryDirectory(prefix='core-pf-thr-')
        Harness.build(cls._tmp.name)

    @classmethod
    def tearDownClass(cls):
        cls._tmp.cleanup()

    def random_table(self, rng, n):
        table, seen = [], set()
        while len(table) < n:
            if rng.random() < 0.8:
                g, b = rng.randint(1, 60000), rng.randint(100000, 130000)
            else:
                g, b = 0, rng.randint(100000, 130000)
            key = pa.thr_key(g, b)
            if key in seen:
                continue
            seen.add(key)
            comm = bytes(rng.choice(b'abcXYZ09 _%=-\x01\xff\x7f') for _ in range(rng.randint(1, 20)))
            table.append((g, b, rng.randint(0, 60000), comm))
        return table

    def decode(self, runs):
        chain = pa.ThrChain()
        for meta, lines, _ in runs:
            for line in lines:
                chain.add_line(line_body(line))
        return chain

    def test_round_trip_full_window(self):
        rng = random.Random(1)
        table = self.random_table(rng, 440)
        (run,) = Harness.run([(7, table, 0, 0)])
        meta, lines, status = run
        self.assertEqual(meta['full'], '1')
        self.assertEqual(status['synced'], '1')
        # ~34 entries per 960 B line, far fewer lines than the 440 text ones
        self.assertLessEqual(len(lines), 20)
        self.assertTrue(all(len(line) + 2 <= 962 for line in lines))
        self.assertEqual(self.decode([run]).state(7), expect(table))

    def test_delta_and_refresh_reconstruct(self):
        rng = random.Random(2)
        table = self.random_table(rng, 300)
        windows, tables = [], {}
        for w in range(100, 150):
            windows.append((w, list(table), 0, 0))
            tables[w] = expect(table)
            for _ in range(rng.randint(0, 4)):            # churn
                op = rng.random()
                if op < 0.3 and len(table) > 50:
                    table.pop(rng.randrange(len(table)))
                elif op < 0.6:
                    table.extend(t for t in self.random_table(rng, 1)
                                 if pa.thr_key(t[0], t[1]) not in expect(table))
                else:
                    i = rng.randrange(len(table))
                    g, b, t, c = table[i]
                    table[i] = (g, b, t + 1, c + b'!') if op < 0.8 else (g, b, t, c[::-1])
            rng.shuffle(table)
        runs = Harness.run(windows)
        chain = self.decode(runs)
        full = [int(m[0]['w']) for m in runs if m[0]['full'] == '1']
        self.assertEqual(full, [100, 116, 132, 148])
        for meta, lines, status in runs:
            self.assertEqual(chain.state(int(meta['w'])), tables[int(meta['w'])], meta)
            if meta['full'] == '0':
                self.assertLessEqual(len(lines), 2, meta)
        self.assertFalse(chain.warnings)
        chain.drop_before(140)
        self.assertEqual(chain.state(149), tables[149])

    def test_duplicates_and_shuffles_send_nothing(self):
        t = [(5, 100500, 5, b'A'), (6, 100600, 6, b'B')]
        runs = Harness.run([(1, t, 0, 0), (2, t[::-1] + t[:1], 0, 0)])
        self.assertEqual(runs[1][0]['full'], '0')
        self.assertEqual(runs[1][1], ['pf core thrb w=2 base=1 p=1/1 -'])

    def test_window_gap_failure_and_cap_force_consistency(self):
        rng = random.Random(3)
        base = self.random_table(rng, 120)
        grown = base + self.random_table(rng, 60)
        grown = [e for i, e in enumerate(grown) if pa.thr_key(e[0], e[1]) not in
                 {pa.thr_key(x[0], x[1]) for x in grown[:i]}]
        runs = Harness.run([
            (10, base, 0, 0),
            (12, base, 0, 0),             # window 11 never printed -> full
            (13, grown, 0, 2),            # second line cannot be written -> next is full
            (14, grown, 0, 0),
            (15, base, 0, 0),             # delta
            (16, grown, 1, 0),            # capped to one line: unsent entries stay unrecorded
            (17, grown, 0, 0),            # the remainder follows as a delta
        ])
        by = {int(m[0]['w']): m for m in runs}
        self.assertEqual([by[w][0]['full'] for w in (10, 12, 13, 14, 15, 16, 17)],
                         ['1', '1', '0', '1', '0', '0', '0'])
        self.assertEqual(by[13][2]['ok'], '0')
        self.assertEqual(by[13][2]['synced'], '0')
        chain = self.decode(runs)
        for w, table in ((10, base), (12, base), (14, grown), (15, base), (17, grown)):
            self.assertEqual(chain.state(w), expect(table), w)
        self.assertLess(len(chain.state(16)), len(expect(grown)))
        self.assertFalse(chain.warnings)

    def test_lost_lines_are_detected_and_healed(self):
        table = [(5, 100500, 5, b'A')]
        more = table + [(6, 100600, 6, b'B')]
        runs = Harness.run([(1, table, 0, 0), (2, more, 0, 0), (3, more, 0, 0)])
        chain = pa.ThrChain()
        for meta, lines, _ in runs:
            if meta['w'] != '2':              # window 2's lines are lost in transit
                for line in lines:
                    chain.add_line(line_body(line))
        chain.state(3)
        self.assertEqual(chain.warnings['thrb delta without base'], 1)
        # a later full table restores exactness
        windows = [(w, more, 0, 0) for w in range(1, 18)]
        runs = Harness.run(windows)
        chain = pa.ThrChain()
        for meta, lines, _ in runs:
            if meta['w'] != '2':
                for line in lines:
                    chain.add_line(line_body(line))
        self.assertEqual(chain.state(17), expect(more))
        self.assertTrue(chain.state(3) != expect(more))


class OldFormat(unittest.TestCase):
    """Old runs carry one text `pf core thr` line per thread; they parse to the same tables."""

    HEADER = ['pf core win w=5 t0=1 t1=2 recs=1 dropped=0 drop=-',
              'pfb core w=5 n=1 abs ' + base64.b64encode(bytes([0, 1, 1, 0, 0, 0, 0])).decode()]
    OLD = ['pf core thr w=5 gtid=7 btid=100700 tgid=7 comm=old name',
           'pf core thr w=5 gtid=0 btid=100800 tgid=0 comm=native']

    def read(self, lines):
        with tempfile.TemporaryDirectory() as d:
            path = Path(d) / 'run.log'
            path.write_text('\n'.join(self.HEADER + lines) + '\n')
            names = {layer: {} for layer in pa.LAYERS}
            names['core'] = {1: 'X'}
            kinds = {layer: set(v.values()) for layer, v in names.items()}
            return pa.read_run(path, kinds, names)

    def test_old_text_and_packed_agree(self):
        entries = []
        for g, b, t, comm in ((7, 100700, 7, b'old name'), (0, 100800, 0, b'native')):
            entries.append(varint(g << 1) + varint(b) + varint(t) + varint(len(comm)) + comm)
        packed = ['pf core thrb w=5 full=1 p=1/1 ' + base64.b64encode(b''.join(entries)).decode()]
        old, old_warn = self.read(self.OLD)
        new, new_warn = self.read(packed)
        self.assertEqual(old[5].threads, {7: dict(btid=100700, tgid=7, comm='old name')})
        self.assertEqual(old[5].host_threads, {100800: dict(name='native')})
        self.assertEqual(new[5].threads, old[5].threads)
        self.assertEqual(new[5].host_threads, old[5].host_threads)
        self.assertFalse([k for k in old_warn if 'thr' in k])
        self.assertFalse([k for k in new_warn if 'thr' in k])


def varint(v):
    out = bytearray()
    while True:
        b = v & 0x7f
        v >>= 7
        out.append(b | 0x80 if v else b)
        if not v:
            return bytes(out)


if __name__ == '__main__':
    unittest.main()
