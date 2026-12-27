#!/usr/bin/env python3
"""What a Windows game's copy protection needs before the game starts, under Proton's Wine on the stock Ubuntu guest: Windows system calls it makes itself, the CPU's debug registers, single steps.

    core-wine-protection.py --slot N --tier 14 --smp 8 --ncpus 8 --blob BLOB [--output F]

Wine is the one of core-wine-reads.py.  fixtures/wineapps/wine_protection.c is the program; on Linux itself all of it passes.  Rows: kind 'wine-protection'.
"""
import importlib.util
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile

HERE = Path(__file__).resolve().parent
ROOT = HERE.parent
spec = importlib.util.spec_from_file_location('core_wine_reads_for_protection', HERE / 'core-wine-reads.py')
wr = importlib.util.module_from_spec(spec)
sys.modules[spec.name] = wr
spec.loader.exec_module(wr)
k5 = wr.k5
PARTS = ('step', 'debug', 'direct')


def gate(q):
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / 'wine_protection.exe'
        subprocess.run(['x86_64-w64-mingw32-gcc', '-O2', '-Wall', '-o', exe, ROOT / 'fixtures/wineapps/wine_protection.c'], check=True)
        program = exe.read_bytes()
    q.wait_ssh()
    q.gssh('grow-root', 'sudo -n resize2fs /dev/vda 2>&1 | tail -2; df -BG / | tail -1', 300, required=False)
    wr.put(q, 'wine_protection.exe', program)
    q.gssh('wine-fetch', f'cd /tmp && curl -fsSL --retry 5 -o w.tar.xz {wr.URL} && test "$(sha256sum w.tar.xz | cut -c1-64)" = {wr.SHA} && sudo tar -xf w.tar.xz -C /opt && rm w.tar.xz && {wr.BIN}/wine --version', 1800)
    out = q.gssh('wineboot', f'env WINEDEBUG=-all {wr.ENV} timeout 1200 {wr.BIN}/wine wineboot --init > /tmp/wineboot.log 2>&1; echo rc=$?; tail -5 /tmp/wineboot.log', 1300)
    q.check('wine-protection-prefix', 'rc=0' in out, out)
    out = q.gssh('protection', f'cd /tmp; env {wr.ENV} timeout 120 {wr.BIN}/wine wine_protection.exe 2>&1; echo rc=$?', 200, required=False)
    rows = {name: (state == 'ok', detail) for name, state, detail in re.findall(r'^PROTECTION (\w+) (\w+) (.*?)\r?$', out, re.M)}
    q.emit(dict(kind='wine-protection', result=rows, output=out[-3000:]))
    q.check('wine-protection', all(rows.get(name, (False,))[0] for name in PARTS), rows or out[-1500:])


def main():
    args = sys.argv[1:]
    slot = k5.slot_of(args)

    def default(flag, value):
        if flag not in args and not any(item.startswith(flag + '=') for item in args):
            sys.argv.extend([flag, str(value)])
    default('--output', ROOT / 'artifacts/core-wine-protection.jsonl')
    default('--ram-mib', 2048)
    q = wr.ReadsGate('wine-protection')
    q.up_args = k5.up_args_for(slot)
    q.extra = dict(ssh_port=k5.ssh_port_for(slot), ready_timeout=int(os.environ.get('K5_READY_TIMEOUT', 900)))
    return q.execute(gate)


if __name__ == '__main__':
    sys.exit(main())
