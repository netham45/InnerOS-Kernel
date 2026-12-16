#!/usr/bin/env python3
"""Build and run tests/ps5_hwdiag_host.c (the MCA/PAT/MTRR report and `pf core mt` formatters), cross-check the event line against the pfhb parser, and check the
source-level contract: only HV-pass-through MSRs are read, the DMAP switch logs every step, the gasp forwarder carries the new line."""
from pathlib import Path
import re
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
INC = ['-Icore/include', '-Icore/entry', '-Icore/host', '-Icore/target/ps5', '-Ikernel/arch/lkl/include']

with tempfile.TemporaryDirectory() as tmp:
    exe = Path(tmp) / 'hwdiag'
    subprocess.run(['gcc', '-std=gnu11', '-O1', '-g', '-Wall', '-Wextra', '-Werror', '-DLKL_TARGET_PS5=1', *INC, 'tests/ps5_hwdiag_host.c', '-o', str(exe)], check=True, cwd=ROOT)
    out = subprocess.run([str(exe)], check=True, capture_output=True, text=True).stdout
assert 'ps5_hwdiag host: OK' in out, out
mt = next(l for l in out.splitlines() if l.startswith('MT ')).removeprefix('MT ')

sys.path.insert(0, str(ROOT / 'ps5/pf'))
import pfhb  # noqa: E402
m = pfhb.parse_mt(mt)
assert m == {'op': 'dmap-switch', 'step': 'stored', 'oldt': 'UC', 'newt': 'WB', 'k': 7, 'tsc': 123456789, 'cpu': 4,
             'pa': 0x200000000, 'bytes': 0xc0000000, 'old': 0x1000001fb, 'new': 0x1000001e3}, m
assert pfhb.parse_mt('pf core hb w=1') is None

# The gasp report prints the memory-type steps of the stream.
import io  # noqa: E402
rows = [dict(t=100.0 + i * 0.02, src='core', k=i, up=1000 + 20 * i, text=t) for i, t in enumerate(
    [mt.strip().replace('step=stored', 'step=begin'), mt.strip(), mt.strip().replace('step=stored', 'step=tlb')])]
buf = io.StringIO()
pfhb.gasp_report(rows, 10, out=buf)
rep = buf.getvalue()
assert '--- memory-type changes (`pf core mt`): 3 steps' in rep, rep
assert 'dmap-switch:tlb pa=0x200000000+0xc0000000 UC->WB entry 0x1000001fb->0x1000001e3' in rep, rep

# Source contracts.
hw = (ROOT / 'core/target/ps5/ps5_hwdiag.c').read_text()
read_msrs = set(re.findall(r'#define MSR_\w+ (0x[0-9a-f]+)u', hw))
# configure_gameos_msr (hv_1060_decomp/src/gameos/msr.cpp) clears the permission-map bits of exactly these reads: MCG_CAP r, MTRRcap r, MTRR var 0x200-0x20f r,
# fixed 0x250/0x258/0x259/0x268-0x26f r, PAT r/w, MCG_STATUS r/w, banks 0x400+4i..+3 for i < MCG_CAP.Count.
assert read_msrs == {'0xfe', '0x179', '0x17a', '0x200', '0x277', '0x401'}, read_msrs
for banned in ('0x17b', '0x2ff', '0xc0002', '0xC0002', 'wrmsr'):
    assert banned not in hw, banned                                # intercepted by the HV, or a write
assert 'fix[PS5_HWDIAG_MTRR_FIX] = { 0x250, 0x258, 0x259, 0x268, 0x269, 0x26a, 0x26b, 0x26c, 0x26d, 0x26e, 0x26f }' in hw
assert 'PS5_HWDIAG_MTRR_VAR 8u' in (ROOT / 'core/target/ps5/ps5_hwdiag.h').read_text()   # 0x200-0x20f = 8 pairs
stage = (ROOT / 'core/target/ps5/ps5_stage.c').read_text()
assert 'ps5_hwdiag_report("init");' in stage
ram = (ROOT / 'core/target/ps5/ps5_ram.c').read_text()
for fn, steps in (('dmap_wb_switch', ('begin', 'stored', 'tlb', 'flushed')), ('dmap_wb_restore', ('begin', 'stored', 'tlb', 'flushed'))):
    body = ram[ram.index(f'static {"int" if fn.endswith("switch") else "void"} {fn}('):]
    body = body[:body.index('\n}\n')]
    op = 'dmap-switch' if fn.endswith('switch') else 'dmap-restore'
    assert [s for s in re.findall(rf'MT_EVENT\("{op}", "(\w+)"', body)] == list(steps), (fn, body)
wl = Path.home() / 'ps5_wayland/compositor/src/ps5wl.c'            # the forwarder lives in the frontend repo: checked when it is next to this one
if wl.exists():
    src = wl.read_text()
    assert '!memcmp(carry, "pf core mt ", 11)' in src and 'ps5gasp_add_source("core", 5, pcomp_gasp_core, NULL)' in src
print('ps5_hwdiag_host: OK')
