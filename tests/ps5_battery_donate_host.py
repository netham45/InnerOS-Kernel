#!/usr/bin/env python3
"""Host check of the battery app's direct-memory donation variants.

The default uses blob RAM. The donation recipe selects KLEAVES or DMAP,
then orders alloc -> donate -> BOOT -> HALT -> RAM_RETURN -> release.
Memory must not be returned or released while the guest may still run.
The donation library itself is tested by tests/ps5_app_donate_host.c.
"""
import re, subprocess, sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
SRC = (ROOT / 'ps5/app/ml_app_battery_probe.c').read_text()
fails = 0
def check(name, cond):
    global fails
    print(('ok   ' if cond else 'FAIL ') + name)
    fails += not cond

def build(out, defs):
    env = {'EXTRA': f"-Icore/include {defs} -I{ROOT}/ps5/app {ROOT}/ps5/app/ps5wl_boot_root.c {ROOT}/ps5/app/ps5wl_boot_spawn.c {ROOT}/ps5/app/ps5wl_boot_bare.c"}
    r = subprocess.run(['bash', 'ps5/app/build_app.sh', LOADER_SRC, 'ps5/app/ml_app_battery_probe.c', out], cwd=ROOT, env={**os.environ, **env}, capture_output=True, text=True)
    return r.returncode == 0, r.stdout + r.stderr

import os
SDK = Path(os.environ.get('HOME', '/')) / 'ps5_wayland/.sdk/bin/prospero-clang'
LOADER_SRC = ROOT / 'build/ps5loader-session-loop-core11/src'
HAVE_SDK = SDK.is_file() and (LOADER_SRC / 'ml_lib1060.c').is_file()
if HAVE_SDK:
    ok1, _ = build('build/ps5core-p3/bat-blob.elf', '')
    ok2, _ = build('build/ps5core-p3/bat-d256.elf', f"-DBAT_DONATE_MIB=256 -DBAT_EXTENT_MIB=16 {ROOT}/ps5/app/ps5wl_donate.c")
    check('blob-RAM variant builds', ok1)
    check('256 MiB donation variant builds', ok2)
else:
    ok1 = ok2 = False
    print('SKIP SDK builds: no prospero SDK / patched loader source in this tree (source-order checks below still run)')
if ok1 and ok2:
    n1 = subprocess.run(['nm', 'build/ps5core-p3/bat-blob.elf'], cwd=ROOT, capture_output=True, text=True).stdout
    n2 = subprocess.run(['nm', 'build/ps5core-p3/bat-d256.elf'], cwd=ROOT, capture_output=True, text=True).stdout
    check('default variant has no donation code', 'ps5wl_donation_donate_ex' not in n1 and 'sceKernelAllocateDirectMemory' not in n1)
    check('donation variant links the library', 'ps5wl_donation_donate_ex' in n2 and 'ps5wl_donation_return' in n2 and 'ps5wl_donation_release' in n2)
body = SRC[SRC.index('int main(void)'):]
order = [body.index(k) for k in ('ps5wl_donation_alloc(', 'ps5wl_donation_donate_ex(', 'ps5wl_probe_boot_root(', 'ps5wl_probe_halt()', 'ps5wl_donation_return(', 'ps5wl_donation_release(')]
check('order: alloc < donate < BOOT < HALT < return < release', order == sorted(order))
recipe = SRC.split('#ifdef BAT_DMAP_GIB', 1)[1].split('#if BAT_DONATE_MIB', 1)[0]
dmap, kleaves = recipe.split('#else', 1)
check('KLEAVES is selected for BAT_DONATE_MIB', '#define BAT_RAM_FLAGS LKL_RAM_F_KLEAVES' in kleaves)
check('DMAP is selected for BAT_DMAP_GIB', '#define BAT_RAM_FLAGS LKL_RAM_F_DMAP' in dmap)
check('selected flag is passed to the donation', 'ps5wl_donation_donate_ex(&dmem_ops, &don, BAT_RAM_FLAGS)' in body)
check('DMAP leaves page-table reserve out of BOOT RAM', '#define BAT_GUEST_MIB BAT_BOOT_MIB' in dmap and
      '#define BAT_BOOT_MIB (BAT_DMAP_GIB * 1024 - (BAT_DMAP_GIB * 1024) / 64)' in dmap)
check('BOOT uses the selected RAM size', 'ps5wl_probe_boot_root(ROOT_IMG, BAT_GUEST_MIB, 3)' in body and
      '#define BAT_GUEST_MIB (BAT_DONATE_MIB ? BAT_DONATE_MIB : 64)' in kleaves)
check('memory returned only when the guest is stopped', re.search(r'if \(donation_live\) \{\s*if \(guest_stopped\) \{\s*rc = ps5wl_donation_return', body) is not None)
check('a failed HALT never returns the memory', 'the donated memory is NOT returned or released' in body)
check('a donate failure leaves nothing to return (library released it)', re.search(r'if \(rc\) \{ donation_live = 0; fail = 1; goto detach; \}', body) is not None)
sys.exit(1 if fails else 0)
