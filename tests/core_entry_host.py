#!/usr/bin/env python3
"""Host unit test for core/entry (self-relocator, INIT validation, vectors, state machine, RESET).

Builds the real core/entry sources with the host compiler plus tests/core_entry_host.c
and runs them.  Writes a JSON record with the real exit status.
"""
import argparse
import json
import os
import subprocess
import sys
import tempfile
import time
from pathlib import Path

ROOT = Path(os.environ.get('CORE_ENTRY_ROOT') or Path(__file__).resolve().parents[1])     # CORE_ENTRY_ROOT: a snapshot with one deliberate defect (tests/core_teardown_mutation.py)
SOURCES = ['entry.S', 'blob_header.c', 'keep.c', 'vec.c', 'ctl.c', 'reset.c', 'boot.c', 'fault.c', 'test_k1.c', 'rootfs.c', 'shutdown.c', 'storage.c', 'lease.c', 'snap_kernel.c', 'guard.c']
VEC_SOURCES = ['vec_regs.c', 'vec_syscall.c', 'vec_build.c', 'vec_dispatch.c', 'vec_trap.c', 'vec_sig.c', 'vec_fast.c', 'vec_trace.c', 'vec_segemu.c', 'vec_umip.c']


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--smp', action='store_true', help='compile SMP entry and exercise the multi-CPU lease watchdog')
    parser.add_argument('--pf-lease', action='store_true', help='exercise PS5 PF long-hold telemetry with host mocks (requires --smp)')
    parser.add_argument('--pf-stacks', action='store_true', help='also enable the legacy profiling stack requester')
    parser.add_argument('--log-only', action='store_true', help='exercise LOG_READ control validation only')
    parser.add_argument('--k1-net-halt', action='store_true', help='run only the K1 native-net HALT ordering regression')
    parser.add_argument('--asan', action='store_true', help='instrument the host fixture with ASan/UBSan')
    parser.add_argument('output', nargs='?', type=Path)
    args = parser.parse_args()
    if args.pf_lease and not args.smp:
        parser.error('--pf-lease requires --smp')
    if args.pf_stacks and not args.pf_lease:
        parser.error('--pf-stacks requires --pf-lease')
    if args.log_only and (args.smp or args.pf_lease):
        parser.error('--log-only cannot be combined with SMP/PF lease')
    if args.k1_net_halt and (args.smp or args.pf_lease or args.log_only):
        parser.error('--k1-net-halt requires the ordinary non-PF K1 fixture')
    cc = os.environ.get('CORE_CC', 'gcc')
    with tempfile.TemporaryDirectory(prefix='core-entry-host-') as tmp:
        exe = str(Path(tmp) / 'core_entry_host')
        cmd = [cc, '-O1', '-g', '-std=gnu11', '-fno-builtin', '-fvisibility=hidden', '-DLKL_CORE_TEST=1',
               *(['-DLKL_SMP=1'] if args.smp else []),
               *(['-DLKL_TEST_LOG_ONLY=1', '-Wno-unused-function'] if args.log_only else []),
               '-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter', '-Wno-missing-field-initializers',
               '-I', str(ROOT / 'core/include'), '-I', str(ROOT / 'core/entry'),
               '-I', str(ROOT / 'core/host'), '-I', str(ROOT / 'core/vec'), '-I', str(ROOT / 'core/mm'), '-I', str(ROOT / 'core/net'), '-I', str(ROOT / 'core/proc'), '-I', str(ROOT / 'core/console'), '-I', str(ROOT / 'core/frame'), '-I', str(ROOT / 'core/bridge'), '-I', str(ROOT / 'core/dev'), '-I', str(ROOT / 'kernel/arch/lkl/include'),
               *[str(ROOT / 'core/entry' / s) for s in SOURCES],
               *[str(ROOT / 'core/vec' / s) for s in VEC_SOURCES],
               str(ROOT / 'core/host/host_ft.c'), str(ROOT / 'core/host/host_mw.c'), str(ROOT / 'core/entry/host_ctl.c'), str(ROOT / 'core/host/host_fs.c'),
               str(ROOT / 'tests/core_entry_host.c'), str(ROOT / 'tests/core_entry_k1_host.c'), '-pthread', '-o', exe]
        if args.asan:
            cmd[1:1] = ['-fsanitize=address,undefined', '-fno-omit-frame-pointer']
        if args.pf_lease:
            cmd = [cc, '-O1', '-g', '-std=gnu11', '-fno-builtin', '-fvisibility=hidden',
                   '-DLKL_CORE_TEST=1', '-DLKL_SMP=1', '-DLKL_PF=1',
                   '-DLKL_TARGET_PS5=1', '-ffunction-sections', '-fdata-sections',
                   '-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter',
                   '-Wno-missing-field-initializers',
                   '-I', str(ROOT / 'core/include'), '-I', str(ROOT / 'core/entry'),
                   '-I', str(ROOT / 'core/target/ps5'), '-I', str(ROOT / 'core/host'),
                   '-I', str(ROOT / 'kernel/arch/lkl/include'),
                   str(ROOT / 'tests/core_lease_pf_host.c'), '-Wl,--gc-sections',
                   '-o', exe]
            if args.pf_stacks:
                cmd.insert(8, '-DLKL_PROF_GROUPS=32')
        build = subprocess.run(cmd, capture_output=True, text=True)
        record = {'test': 'core_entry_host', 'smp': args.smp, 'build_exit': build.returncode, 'build_output': build.stderr}
        if build.returncode == 0:
            started = time.time()
            try:
                run = subprocess.run([exe] + (['k1-net-halt'] if args.k1_net_halt else []), capture_output=True, text=True, timeout=120)
                record.update(exit=run.returncode, timed_out=False, output=run.stdout + run.stderr)
            except subprocess.TimeoutExpired as e:
                record.update(exit=None, timed_out=True, output=(e.stdout or b'').decode(errors='replace'))
            record['seconds'] = round(time.time() - started, 3)
        else:
            record.update(exit=None, timed_out=False)
    print(record.get('output', record['build_output']), end='')
    if args.output:
        args.output.write_text(json.dumps(record, indent=2) + '\n')
    return 0 if record.get('exit') == 0 else 1


if __name__ == '__main__':
    sys.exit(main())
