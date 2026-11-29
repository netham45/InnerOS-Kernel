#!/usr/bin/env python3
"""Run K0 only in an isolated kvm-kmod slot; emit real JSON command records.

The controller is built with the release's native compiler.  A nonzero command
status or a timeout stops the run; no printed PASS marker substitutes for it.
The 11d/14d tiers use the harness's matching WITNESS/INVARIANTS images.
Malformed-image cases precede the positive cycles. FreeBSD reports a rejected
MOD_LOAD as kldload ENOEXEC; the fixture also verifies the fresh EINVAL log.
"""
import argparse
import hashlib
import json
from pathlib import Path
import shlex
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'scripts/kvm-kmod'))
from recovery_budget import RUN_RECOVERY_BUDGET_SECONDS


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--slot', type=int, default=3, choices=range(1, 7))
    p.add_argument('--tier', choices=('11', '11.0', '11d', '14', '14d', '14m'), default='14')
    p.add_argument('--smp', type=int, choices=range(1, 9), metavar='N',
                   help='FreeBSD VM vCPUs, 1..8 (default: 2)')
    p.add_argument('--ncpus', type=int, choices=range(1, 9), metavar='N',
                   help='Record the requested LKL CPU count, 1..8 (K0 does not boot Linux)')
    p.add_argument('--cycles', type=int, default=50)
    p.add_argument('--blob', type=Path, required=True,
                   help='Repository-relative real or explicitly labelled stand-in blob')
    p.add_argument('--blob-kind', choices=('core', 'stand-in'), required=True,
                   help='Stand-in runs exercise loader isolation, not K0 qualification')
    p.add_argument('--abi-headers', type=Path, default=Path('core/include'),
                   help='Matching repository-relative header snapshot for a published blob')
    p.add_argument('--output', type=Path, default=ROOT / 'artifacts/core-k0.jsonl')
    args = p.parse_args()
    if args.cycles < 1:
        p.error('--cycles must be positive')
    blob = args.blob.resolve() if args.blob.is_absolute() else (ROOT / args.blob).resolve()
    try:
        relative_blob = blob.relative_to(ROOT)
    except ValueError:
        p.error('--blob must be inside the repository for slot-scoped sync')
    if not blob.is_file():
        p.error(f'blob does not exist: {blob}')
    abi = (ROOT / args.abi_headers).resolve()
    try:
        relative_abi = abi.relative_to(ROOT)
    except ValueError:
        p.error('--abi-headers must be inside the repository for slot-scoped sync')
    if not abi.is_dir():
        p.error(f'ABI header directory does not exist: {abi}')
    abi_digest = hashlib.sha256()
    for header in sorted(abi.glob('*.h')):
        abi_digest.update(header.name.encode() + b"\x00")
        abi_digest.update(header.read_bytes())
    abi_sha256 = abi_digest.hexdigest()
    digest = hashlib.sha256()
    with blob.open('rb') as stream:
        for chunk in iter(lambda: stream.read(1024 * 1024), b''):
            digest.update(chunk)
    blob_sha256 = digest.hexdigest()
    args.output.parent.mkdir(parents=True, exist_ok=True)
    bundle = abi.parent.parent if abi.name == 'include' and abi.parent.name == 'core' else None
    if bundle is not None and not (bundle / 'manifest.json').is_file():
        bundle = None
    bundle_manifest = None
    bundle_addendum = None
    if bundle is not None:
        try:
            bundle_manifest = json.loads((bundle / 'manifest.json').read_text())
            if bundle_manifest['blob_sha256'] != blob_sha256:
                raise ValueError('bundle belongs to a different blob')
            headers = dict(bundle_manifest['files'])
            addendum_path = bundle / 'addendum.json'
            if addendum_path.is_file():
                bundle_addendum = json.loads(addendum_path.read_text())
                for name, expected in bundle_addendum['files'].items():
                    if name in headers and headers[name] != expected:
                        raise ValueError(f'conflicting bundle header hash: {name}')
                    headers[name] = expected
            for name, expected in headers.items():
                path = (bundle / name).resolve()
                if not path.is_relative_to(bundle):
                    raise ValueError('bundle contains an invalid path')
                if hashlib.sha256(path.read_bytes()).hexdigest() != expected:
                    raise ValueError(f'bundle header hash mismatch: {name}')
        except (OSError, KeyError, ValueError) as error:
            p.error(f'invalid frozen ABI bundle: {error}')
    harness = ROOT / 'scripts/kvm-kmod.py'
    with args.output.open('a') as ledger:
        completed_cases = []
        completed_cycles = 0

        def emit_summary(failure):
            record = dict(kind='summary', tier=args.tier, slot=args.slot,
                          ncpus=args.ncpus,
                          blob=str(relative_blob), blob_kind=args.blob_kind,
                          blob_sha=blob_sha256, blob_sha256=blob_sha256,
                          qualified=failure is None and args.blob_kind == 'core' and args.cycles >= 50,
                          exit_status=int(failure is not None), failure=failure,
                          cycles_requested=args.cycles, cycles_completed=completed_cycles,
                          rejection_cases_completed=completed_cases)
            ledger.write(json.dumps(record, sort_keys=True) + '\n')
            ledger.flush()
            print(json.dumps(record, sort_keys=True), flush=True)

        def invoke(action, *extra, timeout=None):
            cmd = [sys.executable, str(harness), action, '--slot', str(args.slot), *map(str, extra)]
            if timeout is None:
                timeout = (int(extra[extra.index('--timeout') + 1]) + RUN_RECOVERY_BUDGET_SECONDS
                           if action == 'run' else 600)
            timed_out = False
            try:
                r = subprocess.run(cmd, cwd=ROOT, capture_output=True, text=True, timeout=timeout)
                status, stdout, stderr = r.returncode, r.stdout, r.stderr
            except subprocess.TimeoutExpired as e:
                status, timed_out = None, True
                stdout = (e.stdout or b'').decode() if isinstance(e.stdout, bytes) else (e.stdout or '')
                stderr = (e.stderr or b'').decode() if isinstance(e.stderr, bytes) else (e.stderr or '')
            record = dict(tier=args.tier, slot=args.slot, blob=str(relative_blob),
                          ncpus=args.ncpus,
                          command=cmd, exit_status=status, timed_out=timed_out,
                          stdout=stdout, stderr=stderr)
            record['blob_kind'] = args.blob_kind
            record['blob_sha256'] = blob_sha256
            record['abi_headers'] = str(relative_abi)
            record['abi_headers_sha256'] = abi_sha256
            if bundle_manifest is not None:
                record['bundle_manifest'] = bundle_manifest
            if bundle_addendum is not None:
                record['bundle_addendum'] = bundle_addendum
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
            if timed_out or status != 0 or (guest is not None and
                    (guest.get('exit_status') != 0 or guest.get('timed_out') or guest.get('panic_detected'))):
                emit_summary(f'{action} failed: {extra[-1] if extra else action}')
                raise RuntimeError(f'{action} failed; see {args.output}')
            if action == 'run' and guest is None:
                emit_summary('harness did not supply a guest exit-status record')
                raise RuntimeError('harness did not supply a guest exit-status record')
            return guest

        vm_args = ['--smp', args.smp] if args.smp is not None else []
        invoke('up', '--tier', args.tier, *vm_args)
        # Whole source/support trees keep controller dependencies together.
        paths = ['kmod/lkl_loader', 'tools/lklctl', 'core', str(relative_blob)]
        if bundle is not None:
            paths.append(str(bundle.relative_to(ROOT)))
        elif relative_abi != Path('core/include'):
            paths.append(str(relative_abi))
        if bundle is None:
            # Malformed-load cases still need the complete controller SDK.
            sys.path.insert(0, str(ROOT / 'core/build'))
            from includes import closure, controller_inputs, controller_roots
            entries = controller_inputs(ROOT)
            complete, _ = closure(ROOT, entries, controller_roots(ROOT))
            paths.extend(str(path) for path in sorted(set(entries) | set(complete)))
        invoke('sync', *paths)
        if bundle is not None:
            guest_bundle = shlex.quote('/home/builder/lkl-kernel/' +
                                       str(bundle.relative_to(ROOT)))
            invoke('run', '--timeout', '60', '--',
                   'mkdir -p /home/builder/lkl-kernel && '
                   f'cp -R {guest_bundle}/. /home/builder/lkl-kernel/')
        invoke('run', '--timeout', '60', '--',
               'uname -a && freebsd-version && sha256 /boot/kernel/kernel && cc --version')
        guest_abi = '/home/builder/lkl-kernel/' + str(relative_abi)
        module_abi = shlex.quote('LKL_CORE_INCLUDE=' + guest_abi)
        controller_abi = shlex.quote('CPPFLAGS=-I' + guest_abi +
                                    ' -I../../core/host -I../../core/net -I../../core/mm'
                                    ' -I../../include -I../../host/freebsd -I../../src/lkl')
        invoke('run', '--timeout', '300', '--',
               'cd /home/builder/lkl-kernel/kmod/lkl_loader && make clean && '
               f'make LKL_CORE_TEST=1 {module_abi} && '
               f'make -C ../../tools/lklctl clean all {controller_abi} && '
               f'cc -std=gnu11 -Wall -Wextra -Werror -I{shlex.quote(guest_abi)} '
               'test/reject_load.c -o test/reject-load')
        source = shlex.quote('/home/builder/lkl-kernel/' + str(relative_blob))
        invoke('run', '--timeout', '30', '--',
               f'install -m 600 {source} /boot/modules/lkl-core.bin && '
               f'test "$(sha256 -q /boot/modules/lkl-core.bin)" = {blob_sha256}')
        for case in ('old-protocol', 'empty', 'short-header', 'truncated', 'bad-entry'):
            guest = invoke('run', '--timeout', '120', '--',
                   'set -eu; cd /home/builder/lkl-kernel/kmod/lkl_loader; '
                   f'./test/reject-load {source} ./lkl_loader.ko {shlex.quote(case)}; '
                   'vmstat -m > test/malloc.txt; '
                   'while read -r type inuse rest; do '
                   'if [ "$type" = lkl ]; then test "$inuse" = 0; fi; '
                   'done < test/malloc.txt; '
                   f'printf \'{{"rejection_case":"{case}","malloc_lkl_zero":true}}\\n\'')
            # The module framework translates modevent EINVAL to syscall
            # ENOEXEC. Its fresh serial record preserves the original errno.
            observed = any('module_register_init: MOD_LOAD (lkl_loader,' in line and
                           line.strip().endswith('error 22')
                           for line in guest.get('serial_log_tail', '').splitlines())
            check = dict(kind='loader-rejection-errno', case=case, tier=args.tier,
                         slot=args.slot, ncpus=args.ncpus, blob_sha256=blob_sha256,
                         exit_status=0 if observed else 1,
                         module_load_errno=22 if observed else None)
            ledger.write(json.dumps(check, sort_keys=True) + '\n')
            ledger.flush()
            print(json.dumps(check, sort_keys=True), flush=True)
            if not observed:
                emit_summary(f'{case}: no fresh MOD_LOAD EINVAL serial record')
                raise RuntimeError(f'{case}: no fresh MOD_LOAD EINVAL serial record')
            completed_cases.append(case)
        for cycle in range(args.cycles):
            # The controller runs in its own process: exit must precede unload.
            # A failing k0 takes the log ring and the core/task snapshots BEFORE the unload erases them (the matrix's post-driver capture finds no module).
            command = (
                'set -eu; cd /home/builder/lkl-kernel/kmod/lkl_loader; '
                'kldload ./lkl_loader.ko; '
                'k0rc=0; ../../tools/lklctl/lklctl k0 || k0rc=$?; '
                'if [ "$k0rc" -ne 0 ]; then '
                'for c in "snapshot core" "snapshot tasks" "logs"; do printf "\\nDIAG_CAPTURE %s\\n" "$c"; ../../tools/lklctl/lklctl $c 2>&1 || true; done; '
                'kldunload lkl_loader || true; exit "$k0rc"; fi; '
                'kldunload lkl_loader; '
                # malloc type names disappear when their module is unloaded.
                'vmstat -m > test/malloc.txt; '
                'while read -r type inuse rest; do '
                'if [ "$type" = lkl ]; then test "$inuse" = 0; fi; '
                'done < test/malloc.txt; '
                f'printf \'{{"cycle":{cycle},"malloc_lkl_zero":true}}\\n\'')
            invoke('run', '--timeout', '120', '--', command)
            completed_cycles += 1
        emit_summary(None)
    return 0


if __name__ == '__main__':
    try:
        sys.exit(main())
    except (OSError, RuntimeError) as e:
        print(str(e), file=sys.stderr)
        sys.exit(1)
