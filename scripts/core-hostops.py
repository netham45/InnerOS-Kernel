#!/usr/bin/env python3
"""In-kernel host-layer selftest (core/host/host_selftest.c) and K5 net loopback selftest (core/net/net_selftest.c) in a disposable kvm-kmod slot.

Needs a blob built with LKL_CORE_TEST=1 (op 0x1010).  Each cycle: kldload the
loader, run `lklctl test-hostops` (the selftest brings the host layer up, runs
sem/mutex/thread/tls/timer/RAM/log/DEAD checks on the real kernel and tears it
down), verify kproc "lkl" is gone, kldunload, require vmstat -m `lkl` == 0.
Every command's real exit status / timed_out is recorded; nothing prints a PASS
marker in place of a status.
"""
import argparse
import hashlib
import json
from pathlib import Path
import shlex
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--slot', type=int, default=6, choices=range(1, 7))
    p.add_argument('--tier', choices=('11', '14'), default='14')
    p.add_argument('--cycles', type=int, default=5)
    p.add_argument('--blob', type=Path, default=Path('build/core-test/lkl-core.bin'))
    p.add_argument('--no-dead', action='store_true')
    p.add_argument('--skip-net', action='store_true', help='blob has no core/net (K5) self test')
    p.add_argument('--skip-mm', action='store_true', help='blob has no core/mm projection self test (op 0x1012)')
    p.add_argument('--no-up', action='store_true', help='VM already up')
    p.add_argument('--output', type=Path, default=ROOT / 'artifacts/core-hostops.jsonl')
    a = p.parse_args()
    blob = a.blob.resolve() if a.blob.is_absolute() else (ROOT / a.blob).resolve()
    rel = blob.relative_to(ROOT)
    if not blob.is_file():
        p.error(f'blob does not exist: {blob}')
    bundle = blob.parent / 'bundle'
    try:
        manifest = json.loads((bundle / 'manifest.json').read_text())
        if manifest['blob_sha256'] != hashlib.sha256(blob.read_bytes()).hexdigest():
            raise ValueError('bundle belongs to a different blob')
        for name, expected in manifest['files'].items():
            entry = (bundle / name).resolve()
            if not entry.is_relative_to(bundle.resolve()) or hashlib.sha256(entry.read_bytes()).hexdigest() != expected:
                raise ValueError('sealed SDK file mismatch: ' + name)
        relative_bundle = bundle.relative_to(ROOT)
    except (OSError, KeyError, ValueError) as error:
        p.error(f'missing or mismatched sealed SDK: {error}')
    a.output.parent.mkdir(parents=True, exist_ok=True)
    harness = ROOT / 'scripts/kvm-kmod.py'
    with a.output.open('a') as ledger:
        def invoke(action, *extra, timeout=600):
            cmd = [sys.executable, str(harness), action, '--slot', str(a.slot), *map(str, extra)]
            timed_out = False
            try:
                r = subprocess.run(cmd, cwd=ROOT, capture_output=True, text=True, timeout=timeout)
                status, out, err = r.returncode, r.stdout, r.stderr
            except subprocess.TimeoutExpired as e:
                status, timed_out = None, True
                out = (e.stdout or b'').decode() if isinstance(e.stdout, bytes) else (e.stdout or '')
                err = (e.stderr or b'').decode() if isinstance(e.stderr, bytes) else (e.stderr or '')
            rec = dict(tier=a.tier, slot=a.slot, blob=str(rel), command=cmd, exit_status=status,
                       timed_out=timed_out, stdout=out, stderr=err)
            guest = None
            for line in reversed(out.splitlines()):
                try:
                    v = json.loads(line)
                except json.JSONDecodeError:
                    continue
                if isinstance(v, dict) and 'exit_status' in v:
                    guest = v
                    break
            if guest is not None:
                rec['guest'] = guest
            ledger.write(json.dumps(rec, sort_keys=True) + '\n')
            ledger.flush()
            print(json.dumps(rec, sort_keys=True), flush=True)
            if timed_out or status != 0 or (guest is not None and (
                    guest.get('exit_status') != 0 or guest.get('timed_out') or guest.get('panic_detected'))):
                raise RuntimeError(f'{action} failed; see {a.output}')
            if action == 'run' and guest is None:
                raise RuntimeError('harness did not supply a guest exit-status record')
            return guest

        if not a.no_up:
            invoke('up', '--tier', a.tier)
        invoke('sync', 'kmod/lkl_loader', 'tools/lklctl', str(relative_bundle), str(rel))
        frozen = shlex.quote('/home/builder/lkl-kernel/' + str(relative_bundle))
        invoke('run', '--timeout', '120', '--',
               f'cp -R {frozen}/. /home/builder/lkl-kernel/')
        invoke('run', '--timeout', '300', '--',
               'cd /home/builder/lkl-kernel/kmod/lkl_loader && make clean && make LKL_CORE_TEST=1 && '
               'make -C ../../tools/lklctl clean all')
        src = shlex.quote('/home/builder/lkl-kernel/' + str(rel))
        invoke('run', '--timeout', '30', '--', f'install -m 600 {src} /boot/modules/lkl-core.bin')
        flags = ' --no-dead' if a.no_dead else ''
        net = '' if a.skip_net else '../../tools/lklctl/lklctl test-net; '
        net += '' if a.skip_mm else '../../tools/lklctl/lklctl test-mm 2>test/mm.err; '
        for cycle in range(a.cycles):
            cmd = (
                'set -eu; cd /home/builder/lkl-kernel/kmod/lkl_loader; '
                'if kldstat -q -m lkl_loader; then kldunload lkl_loader; fi; '
                'kldload ./lkl_loader.ko; '
                f'../../tools/lklctl/lklctl test-hostops{flags}; ' + net +
                # kproc "lkl" must be gone once the selftest tore the host down.  The ps output goes to a file
                # (set -e catches a failing ps) and is parsed afterwards, so a broken ps cannot read as "gone".
                'i=0; while :; do ps -ax -o comm= > test/proc.txt; '
                'if grep -qx lkl test/proc.txt; then [ $i -lt 50 ] || { echo kproc_lkl_still_alive; exit 1; }; '
                'sleep 0.1; i=$((i+1)); else break; fi; done; '
                'test -s test/proc.txt; '
                'kldunload lkl_loader; '
                'vmstat -m > test/malloc.txt; '
                'while read -r type inuse rest; do if [ "$type" = lkl ]; then test "$inuse" = 0; fi; '
                'done < test/malloc.txt; '
                f'printf \'{{"cycle":{cycle},"kproc_gone":true,"malloc_lkl_zero":true}}\\n\'')
            invoke('run', '--timeout', '120', '--', cmd, timeout=180)
    return 0


if __name__ == '__main__':
    try:
        sys.exit(main())
    except (OSError, RuntimeError) as e:
        print(str(e), file=sys.stderr)
        sys.exit(1)
