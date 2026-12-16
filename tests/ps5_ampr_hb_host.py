#!/usr/bin/env python3
"""Build and run tests/ps5_ampr_hb_host.c (pf window-boundary heartbeat lock formatter), and check the heartbeat's source-level contract."""
from pathlib import Path
import re
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
INC = ['-Icore/include', '-Icore/entry', '-Icore/host', '-Icore/target/ps5', '-Ikernel/arch/lkl/include']

with tempfile.TemporaryDirectory() as tmp:
    exe = Path(tmp) / 'hb'
    subprocess.run(['gcc', '-std=gnu11', '-O1', '-g', '-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter', '-Wno-unused-function',
                    '-DPS5_HOST_TEST=1', '-DLKL_TARGET_PS5=1', *INC, 'tests/ps5_ampr_hb_host.c', '-o', str(exe)], check=True, cwd=ROOT)
    out = subprocess.run([str(exe)], check=True, capture_output=True, text=True).stdout
    assert 'AMPR hb host: OK' in out, out

# The heartbeat is read-only: the formatter takes no lock and calls nothing but the formatter.
diag = (ROOT / 'core/target/ps5/ps5_ampr_diag.c').read_text()
body = diag[diag.index('int ps5_ampr_diag_hb('):]
assert 'mtx_lock' not in body and 'trylock' not in body and 'lki->' not in body, 'heartbeat must not take locks'

# The core thread writes the line the frontend and tools/pf tooling look for, from the PF ring (never the lease or a fault path).
pf = (ROOT / 'core/target/ps5/ps5_pf.c').read_text()
assert '"\\npf core hb w=%llu o=%lld k=%llu pfm=%x cs=%u/%llu ss=%llu/%u/%u/%u/%llu t=%u tsc=%llu sc=%u/%u/%u/%u mw=%llu"' in pf
assert re.search(r'pf\.hb = host_thread_create_named\(pf_hb, NULL, "lkl-pf-hb"\)', pf)
assert 'lkl_host_pf_log_write(line, n)' in pf
hb = pf[pf.index('static void\npf_hb(void'):]
hb = hb[:hb.index('\n}\n')]
assert 'lkl_cpu' not in hb and 'proc_lock' not in hb and 'mtx_lock' not in hb

# Sampler hooks are weak in the files that do not own ps5_pf.c.
for rel in ('core/proc/proc_core.c', 'core/target/ps5/ps5_prof.c'):
    text = (ROOT / rel).read_text()
    assert '__attribute__((weak))' in text and 'PF_HB_SAMP' in text, rel
print('ps5_ampr_hb_host: passed')
