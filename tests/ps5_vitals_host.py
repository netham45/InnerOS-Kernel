#!/usr/bin/env python3
"""Build and run tests/ps5_vitals_host.c (the `pf core vit` formatter), cross-check it against the pfhb parser, and check the source-level contract of the
between-windows heartbeat."""
from pathlib import Path
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
INC = ['-Icore/include', '-Icore/entry', '-Icore/host', '-Icore/target/ps5', '-Ikernel/arch/lkl/include']

with tempfile.TemporaryDirectory() as tmp:
    exe = Path(tmp) / 'vit'
    subprocess.run(['gcc', '-std=gnu11', '-O1', '-g', '-Wall', '-Wextra', '-Werror', '-DLKL_TARGET_PS5=1', *INC, 'tests/ps5_vitals_host.c', '-o', str(exe)],
                   check=True, cwd=ROOT)
    out = subprocess.run([str(exe)], check=True, capture_output=True, text=True).stdout
    assert 'ps5_vitals host: OK' in out, out
    sample = next(l for l in out.splitlines() if l.startswith('SAMPLE ')).removeprefix('SAMPLE ')
    subprocess.run(['gcc', '-std=gnu11', '-O1', '-g', '-Wall', '-Wextra', '-Werror', '-DLKL_TARGET_PS5=1', *INC, 'tests/ps5_risk_host.c', '-o', str(exe)],
                   check=True, cwd=ROOT)
    subprocess.run([str(exe)], check=True)

# The parser the tools use reads exactly what the formatter writes.
sys.path.insert(0, str(ROOT / 'ps5/pf'))
import pfhb  # noqa: E402
vit = pfhb.parse_vit(sample)
assert vit and vit['k'] == 7 and vit['tsc'] == 1000 and vit['dt'] == 50000, vit
assert vit['blk'] == {'r': 1, 'r2': 2, 'w': 3, 'w2': 4, 'f': 5, 'e': 6, 'x': 8, 't': 9}, vit['blk']
assert vit['vec']['s'] == 14 and vit['vec']['f'] == 15 and vit['vec']['de'] == 23 and vit['vec']['sk'] == 21, vit['vec']
assert vit['net'] == {'tx': 10, 'l': 13}, vit['net']
assert vit['mm']['rw'] == 25 and vit['mm']['u'] == 27 and vit['mm']['sh'] == 30, vit['mm']
assert vit['pt'] == {'f': 31, 'm': 32, 'r': 33}, vit['pt']
assert vit['gpu']['q'] == 34 and vit['gpu']['fd'] == 41 and vit['gpu']['sf'] == 45 and vit['gpu']['l'] == 38, vit['gpu']
assert vit['win'] == {'s': 48, 'm': 49, 'i': 50, 'r': 51, 'f': 52, 'k': 53, 'o': 54}, vit['win']
assert vit['ram'] == {'x': 59, 'm': 60, 'w': 61, 'p': 62, 'mp': 63, 'un': 64}, vit['ram']
assert vit['shm'] == {'l': 55, 'm': 56, 'u': 57, 'r': 58}, vit['shm']
assert vit['snd'] == {'tx': 46, 'e': 47}, vit['snd']

# INFRA_GAUGE round trip: what ps5_gauge_pack encoded (C) is what pf_analyze.decode_gauge reads, and the `gg=` tail parses in pfhb and shows up in describe().
import pf_analyze as pa  # noqa: E402
want0 = {'pt_free': 101, 'pt_min': 102, 'pt_refused': 103, 'mm_shortage': 4}
want1 = {'gpu_ctx_live': 105, 'gpu_fences_pending': 106, 'net_live': 4294967295, 'blk_workers': 108}
gauges = [tuple(map(int, l.split()[1:])) for l in out.splitlines() if l.startswith('GAUGE ')]
assert len(gauges) == 4, gauges
for (a, b, c), (phase, gset, want) in zip(gauges, [('open', 0, want0), ('open', 1, want1), ('close', 0, want0), ('close', 1, want1)]):
    assert pa.decode_gauge(a, b, c) == (phase, 0x23456789, want), (phase, gset, pa.decode_gauge(a, b, c))
assert pa.decode_gauge(2, 0, 0) is None                       # unknown set
rec = type('R', (), {})
recs = []
for a, b, c in gauges:
    r = rec()
    r.kind, r.a, r.b, r.c = 'INFRA_GAUGE', a, b, c
    recs.append(r)
assert pa.gauge_rows(recs) == {'open': {**want0, **want1}, 'close': {**want0, **want1}}
hbtail = next(l for l in out.splitlines() if l.startswith('HBTAIL')).removeprefix('HBTAIL ')
assert hbtail == 'gg=101/102/103/4/105/106/4294967295/108', hbtail
assert pfhb.parse_gauge(pfhb.fields(hbtail)['gg']) == {**want0, **want1}
assert pfhb.parse_gauge('1/2/3') is None and pfhb.parse_gauge(None) is None
hbline = ('pf core hb w=123 o=-5 k=9 pfm=f cs=3/820 ss=100/0/0/384/0 t=0 tsc=1 sc=5/384/12/2 mw=1 ' + hbtail + ' sp=2754 pm=0>0 ao=109')
desc = pfhb.describe('core', pfhb.fields(hbline))
assert 'gauges: pt_free=101 pt_min=102 pt_refused=103 mm_shortage=4 gpu_ctx_live=105' in desc and 'blk_workers=108' in desc, desc
print('GAUGE_SAMPLE ' + hbtail)
for (a, b, c) in gauges:
    print('GAUGE_REC', pa.decode_gauge(a, b, c))

# The snapshot is counters only: no lock, no kernel memory, no host call.
snap = (ROOT / 'core/target/ps5/ps5_vitals.c').read_text()
for banned in ('mtx_lock', 'lki->', 'trylock', 'lkl_printf', 'ps5_ptpool_sample', 'host_mem'):
    assert banned not in snap, f'vitals snapshot must stay lock-free and silent: {banned}'

# The hb thread writes the line into the PF ring on its own cadence, in the same loop as the heartbeat; the panic record needs both vitals files in every build profile.
pf = (ROOT / 'core/target/ps5/ps5_pf.c').read_text()
assert 'static void\npf_vit_emit(uint64_t now)' in pf
hb = pf[pf.index('static void\npf_hb(void'):]
hb = hb[:hb.index('\n}\n')]
assert 'pf_vit_emit(now);' in hb and 'PF_HB_IDLE_MS' in hb
assert 'lkl_cpu' not in hb and 'proc_lock' not in hb and 'mtx_lock' not in hb
vit_fn = pf[pf.index('static void\npf_vit_emit'):]
vit_fn = vit_fn[:vit_fn.index('\n}\n')]
assert 'lkl_host_pf_log_write(line, n)' in vit_fn and 'lkl_printf' not in vit_fn
mk = (ROOT / 'core/build/core.mk').read_text()
assert '\nCORE_SOURCES += core/target/ps5/ps5_vitals.c core/target/ps5/ps5_vitals_fmt.c' in mk
print('ps5_vitals_host: passed')
