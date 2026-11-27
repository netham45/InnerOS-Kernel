#!/usr/bin/env python3
"""K0-pagecache: BOOT must succeed on a guest whose RAM is mostly clean page cache.  One slot, one tier, real JSON command records.

Why this test exists (v16.3 BOOT ENOMEM).  A 4 GiB FreeBSD guest that has just read a multi-GB file has a small free list and hundreds of thousands of
inactive page-cache pages.  LKL BOOT needs 2 GiB of wired 4 KiB pages, so it must outrun the page daemon: the allocator drained the free list to the reserve,
the daemon (14.4: PID-controlled scan, then a 100 ms rest) had not yet freed pages, and BOOT failed with ENOMEM after a few hundred MB while the cache held
plenty to reclaim.  kmod/lkl_loader/lkl_pagealloc.h now waits for the daemon while the free count rises (bounded).  This driver is the regression gate:

  1. build the PRODUCTION loader (LKL_CORE_TEST unset) and the controller from the frozen bundle that matches the blob, install the blob;
  2. write a file of 80% of physical memory and read it back before every cycle, so the page cache holds it (precondition checked in the guest:
     at least 1 GiB inactive, and fewer free pages than the BOOT needs, so the BOOT cannot succeed without reclaiming);
  3. per cycle: kldload, init, `boot --ram-mib 2048` MUST exit 0, state MUST be 2 (booted), the shmem_init log line MUST say ok; then halt, unload.

Any failing cycle fails the run: no retry, no waiver.  The first draft of the fix failed 3 of 5 cycles on 14.4 and the pre-fix loader 5 of 6, so
CYCLES = 8 consecutive passes per tier is a strong gate.  Records are the harness's own `run` records plus one `cycle` record per cycle; the closing
`summary` record carries qualified=True only if every cycle passed.
"""
import argparse
import hashlib
import json
from pathlib import Path
import shlex
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / 'scripts/kvm-kmod'))
from recovery_budget import RUN_RECOVERY_BUDGET_SECONDS

GUEST = '/home/builder/lkl-kernel'
CACHE_FILE = '/var/tmp/lkl-pagecache.bin'
MIN_INACTIVE_PAGES = 262144      # 1 GiB of 4 KiB pages
CYCLE_SCRIPT = r'''set -eu
L={guest}/tools/lklctl/lklctl
D={guest}/kmod/lkl_loader
test -x "$L"
test -f "$D/lkl_loader.ko"
cd "$D"
cat {cache} > /dev/null
free=$(sysctl -n vm.stats.vm.v_free_count)
inact=$(sysctl -n vm.stats.vm.v_inactive_count)
test "$inact" -ge {min_inactive}
test $((free * 4096)) -lt $(({ram_mib} * 1048576))
kldload ./lkl_loader.ko
rc=0
out=$("$L" init 2>&1) || rc=$?
test "$rc" -eq 0
boot_rc=0
boot=$("$L" boot --ram-mib {ram_mib} --cmdline loglevel=7 2>&1) || boot_rc=$?
state=$("$L" state 2>&1) || true
shmem=$("$L" logs 2>/dev/null | grep -a "lkl-host: shmem_init" | head -1 | tr -d '"\\') || true
# A failed or DEAD boot: take the ring and the core/task snapshots BEFORE halt/unload erase them (the matrix capture after the driver finds no module).
state_ok=0
case "$state" in *\"state\":2*) state_ok=1;; esac
if [ "$boot_rc" -ne 0 ] || [ "$state_ok" -ne 1 ]; then
    for c in "snapshot core" "snapshot tasks" "logs"; do printf '\nDIAG_CAPTURE %s\n' "$c"; "$L" $c 2>&1 | tail -c 60000 || true; done
fi
"$L" halt > /dev/null 2>&1 || true
kldunload lkl_loader
printf '{{"kind":"cycle","cycle":{cycle},"free_pages":%s,"inactive_pages":%s,"boot_rc":%s,"boot":"%s","state":"%s","shmem":"%s"}}\n' \
    "$free" "$inact" "$boot_rc" "$(printf %s "$boot" | tr -d '"\\' | tr '\n' ' ')" "$(printf %s "$state" | tr -d '"\\' | tr '\n' ' ')" "$shmem"
test "$boot_rc" -eq 0
case "$state" in *\"state\":2*) ;; *) exit 1;; esac
case "$shmem" in *"shmem_init ok"*) ;; *) exit 1;; esac
'''


def main(argv=None):
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--slot', type=int, default=3, choices=range(1, 7))
    p.add_argument('--tier', choices=('11', '11.0', '14'), default='14')
    p.add_argument('--blob', type=Path, required=True, help='Repository-relative PRODUCTION blob; its bundle/ must sit beside it')
    p.add_argument('--cycles', type=int, default=8)
    p.add_argument('--ram-mib', type=int, default=2048)
    p.add_argument('--output', type=Path, default=ROOT / 'artifacts/core-k0-pagecache.jsonl')
    args = p.parse_args(argv)
    if args.cycles < 1 or args.ram_mib < 512:
        p.error('cycles must be positive and ram-mib at least 512')
    blob = args.blob if args.blob.is_absolute() else ROOT / args.blob
    blob = blob.resolve()
    try:
        relative_blob = blob.relative_to(ROOT)
    except ValueError:
        p.error('--blob must be inside the repository for slot-scoped sync')
    if not blob.is_file():
        p.error(f'blob does not exist: {blob}')
    bundle = blob.parent
    manifest = json.loads((bundle / 'bundle/manifest.json').read_text())
    blob_sha256 = hashlib.sha256(blob.read_bytes()).hexdigest()
    if manifest['blob_sha256'] != blob_sha256:
        p.error('bundle belongs to a different blob')
    bundle = bundle / 'bundle'
    for name, expected in dict(manifest['files']).items():
        path = (bundle / name).resolve()
        if not path.is_relative_to(bundle) or hashlib.sha256(path.read_bytes()).hexdigest() != expected:
            p.error(f'bundle header hash mismatch: {name}')
    relative_bundle = bundle.relative_to(ROOT)
    guest_abi = f'{GUEST}/{relative_bundle}/core/include'
    harness = ROOT / 'scripts/kvm-kmod.py'
    args.output.parent.mkdir(parents=True, exist_ok=True)
    state = dict(cycles=0, failure=None, failed_cycle=None)
    with args.output.open('a') as ledger:
        def summary(failure):
            record = dict(kind='summary', test='k0-pagecache', tier=args.tier, slot=args.slot, blob=str(relative_blob),
                          blob_kind='core', blob_sha256=blob_sha256, ram_mib=args.ram_mib,
                          cycles_requested=args.cycles, cycles_completed=state['cycles'],
                          qualified=failure is None, exit_status=int(failure is not None), failure=failure)
            ledger.write(json.dumps(record, sort_keys=True) + '\n')
            ledger.flush()
            print(json.dumps(record, sort_keys=True), flush=True)

        def invoke(action, *extra, timeout=None):
            cmd = [sys.executable, str(harness), action, '--slot', str(args.slot), *map(str, extra)]
            if timeout is None:
                timeout = int(extra[extra.index('--timeout') + 1]) + RUN_RECOVERY_BUDGET_SECONDS if action == 'run' else 600
            timed_out = False
            try:
                r = subprocess.run(cmd, cwd=ROOT, capture_output=True, text=True, timeout=timeout)
                status, stdout, stderr = r.returncode, r.stdout, r.stderr
            except subprocess.TimeoutExpired as e:
                status, timed_out = None, True
                stdout = (e.stdout or b'').decode() if isinstance(e.stdout, bytes) else (e.stdout or '')
                stderr = (e.stderr or b'').decode() if isinstance(e.stderr, bytes) else (e.stderr or '')
            record = dict(kind='command', tier=args.tier, slot=args.slot, command=cmd, exit_status=status,
                          timed_out=timed_out, stdout=stdout, stderr=stderr, blob_sha256=blob_sha256)
            guest = None
            for line in reversed(stdout.splitlines()):
                try:
                    value = json.loads(line)
                except json.JSONDecodeError:
                    continue
                if isinstance(value, dict) and 'exit_status' in value:
                    guest = value
                    break
            if guest is not None:
                record['guest'] = guest
            ledger.write(json.dumps(record, sort_keys=True) + '\n')
            ledger.flush()
            print(json.dumps(record, sort_keys=True), flush=True)
            failed = (timed_out or status != 0 or (guest is not None and (
                guest.get('exit_status') != 0 or guest.get('timed_out') or guest.get('panic_detected'))))
            if action == 'run' and guest is None:
                failed = True
            return guest, failed

        def step(action, *extra, label=None):
            guest, failed = invoke(action, *extra)
            if failed:
                raise RuntimeError(f'{label or action} failed; see {args.output}')
            return guest

        try:
            step('up', '--tier', args.tier)
            step('sync', 'kmod/lkl_loader', 'tools/lklctl', 'core', str(relative_blob), str(relative_bundle))
            q_bundle = shlex.quote(f'{GUEST}/{relative_bundle}')
            step('run', '--timeout', '60', '--', f'mkdir -p {GUEST} && cp -R {q_bundle}/. {GUEST}/')
            step('run', '--timeout', '60', '--', 'uname -a && freebsd-version && sysctl hw.physmem vm.ndomains && cc --version')
            abi = shlex.quote('LKL_CORE_INCLUDE=' + guest_abi)
            cpp = shlex.quote('CPPFLAGS=-I' + guest_abi + ' -I../../core/host -I../../core/net -I../../core/mm'
                              ' -I../../include -I../../host/freebsd -I../../src/lkl')
            step('run', '--timeout', '600', '--',
                 f'set -eu; cd {GUEST}/kmod/lkl_loader && make clean && make {abi} && '
                 f'make -C ../../tools/lklctl clean all {cpp} && test -f lkl_loader.ko && test -x ../../tools/lklctl/lklctl')
            source = shlex.quote(f'{GUEST}/{relative_blob}')
            step('run', '--timeout', '30', '--',
                 f'set -eu; install -m 600 {source} /boot/modules/lkl-core.bin && '
                 f'test "$(sha256 -q /boot/modules/lkl-core.bin)" = {blob_sha256}')
            step('run', '--timeout', '600', '--',
                 f'set -eu; MB=$(( $(sysctl -n hw.physmem) / 1048576 * 80 / 100 )); '
                 f'dd if=/dev/zero of={CACHE_FILE} bs=1m count="$MB" && sync && ls -l {CACHE_FILE}')
            for cycle in range(args.cycles):
                script = CYCLE_SCRIPT.format(guest=GUEST, cache=CACHE_FILE, min_inactive=MIN_INACTIVE_PAGES,
                                             ram_mib=args.ram_mib, cycle=cycle)
                step('run', '--timeout', '300', '--', script, label=f'cycle {cycle}')
                state['cycles'] += 1
            summary(None)
        except RuntimeError as error:
            summary(str(error))
        finally:
            # Disposable file in a disposable guest; the matrix resets the slot, a direct run must not leave 3 GB behind.
            invoke('run', '--timeout', '60', '--', f'rm -f {CACHE_FILE}')
    return 0 if state['cycles'] == args.cycles else 1


if __name__ == '__main__':
    sys.exit(main())
