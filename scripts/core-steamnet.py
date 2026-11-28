#!/usr/bin/env python3
"""Socket-API parity matrix in the guest (fixtures/steam_sockopt_matrix.c, host sockets) on a FreeBSD slot VM: `core-steamnet.py --blob BLOB --slot N --tier 11|14 [--matrix-out FILE]`.
The fixture prints `M|case|result` lines (as uid 1000 after bringing lo up); they are saved to FILE (default artifacts/steamnet-matrix-t<tier>.txt) and diffed against the same fixture run
natively by scripts/steam_sockopt_diff.py.  Nothing touches a PS5: every run is on a kvmhost slot VM (record the slot in artifacts/slot-owners.json first, free it afterwards)."""
import importlib.util
import os
from pathlib import Path
import sys

ROOT = Path(__file__).resolve().parents[1]
_spec = importlib.util.spec_from_file_location('core_k2', Path(__file__).with_name('core-k2.py'))
common = importlib.util.module_from_spec(_spec)
sys.modules[_spec.name] = common
_spec.loader.exec_module(common)
common.ASM_FIXTURES = ()
common.C_FIXTURES = ('kmod_init', 'steam_sockopt_matrix')
os.environ.setdefault('K2_BOOT_EXTRA', '--netdev')


def gate(q, out):
    pid = q.spawn('matrix', q.fixture_dir_linux + '/steam_sockopt_matrix-linux')
    q.wait('matrix', pid)
    text = q.logs('matrix-final')
    lines = [l.rstrip('\r') for l in text.splitlines() if l.startswith('M|')]
    out.write_text('\n'.join(lines) + '\n')
    q.check('matrix-complete', bool(lines) and lines[-1].startswith('M|done'), dict(lines=len(lines), out=str(out)))


def main():
    args = sys.argv[1:]
    out = None
    if '--matrix-out' in args:
        i = args.index('--matrix-out'); out = Path(args[i + 1]); del args[i:i + 2]
    sys.argv[1:] = args
    tier = args[args.index('--tier') + 1] if '--tier' in args else '14'
    out = out or ROOT / f'artifacts/steamnet-matrix-t{tier}.txt'
    if '--output' not in args:
        sys.argv.extend(['--output', str(ROOT / f'artifacts/core-steamnet-t{tier}.jsonl')])
    if '--ram-mib' not in args:
        sys.argv.extend(['--ram-mib', '256'])
    q = common.Qualification('steamnet')
    q.up_args = ()
    q.planned = ['matrix-complete']
    return q.execute(lambda value: gate(value, out))


if __name__ == '__main__':
    sys.exit(main())
