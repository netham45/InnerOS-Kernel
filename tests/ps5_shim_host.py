#!/usr/bin/env python3
"""Host tests of the PS5 entry shims, staged bring-up and import/ABI tables (core/target/ps5).

Builds tests/ps5_shim_host.c twice with the host compiler and runs both:
  M1      entry_ps5.S alone (PS5_CORE_STAGES=0): hello/FINI shims; plus a disassembly audit that the whole text has exactly
          the two stores into td_retval[0], no call, no relocation, no GOT.
  staged  the real core/entry + vec_build + log ring + ps5_stage.c + ps5_tables.c over a fake 10.60 kernel.
Also checks that the generated ps5_bound_table.h is current.  Writes a JSON record when given a path; exit 0 only when
everything passed.
"""
import json
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
CC = os.environ.get('CORE_CC', 'gcc')
INC = ['-I' + str(ROOT / d) for d in ('tests', 'core/include', 'core/entry', 'core/host', 'core/vec', 'core/mm', 'core/net', 'core/proc',
                                       'core/console', 'core/frame', 'core/bridge', 'core/dev', 'kernel/arch/lkl/include',
                                       'core/target/ps5')]
COMMON = ['-O1', '-g', '-std=gnu11', '-fno-builtin', '-fno-stack-protector', '-fvisibility=hidden', '-no-pie',
          '-DLKL_CORE_TEST=0', '-DLKL_TARGET_PS5=1', '-DLKL_PS5_I386=1', '-DPS5_HOST_TEST=1', '-Wall', '-Wextra', '-Werror',
          '-Wno-unused-parameter', '-Wno-missing-field-initializers', *INC]
STAGED_SOURCES = ['core/entry/entry.S', 'core/entry/blob_header.c', 'core/entry/keep.c', 'core/entry/vec.c', 'core/entry/ctl.c',
                  'core/vec/vec_build.c', 'core/host/host_log.c', 'core/host/host_str.c', 'core/target/ps5/ps5_stage.c', 'core/target/ps5/ps5_exit.c', 'core/target/ps5/ps5_sig_scratch.c',
                  'core/target/ps5/ps5_tables.c', 'core/target/ps5/ps5_adapt.c', 'core/target/ps5/ps5_mm_adapt.c', 'core/target/ps5/ps5_ram.c', 'core/target/ps5/ps5_ptpool.c', 'core/target/ps5/ps5_ram_selftest.c', 'core/target/ps5/ps5_mm_selftest.c', 'core/target/ps5/mm_pte.c', 'core/target/ps5/ps5_cfi.c', 'tests/ps5_cfi_fake_tu.c', 'core/target/ps5/ps5_ad_wait.c', 'core/target/ps5/ps5_ad_thread1.c', 'core/target/ps5/ps5_ad_thread2.c', 'core/target/ps5/ps5_ad_fpu.c', 'core/target/ps5/ps5_ad_signal.c', 'core/target/ps5/ps5_ad_fdnet.c', 'core/target/ps5/ps5_ad_bridgenet.c', 'core/target/ps5/ps5_ad_shmkq.c']
STAGED_SOURCES += ['core/target/ps5/ps5_ad_shmmap.c', 'core/target/ps5/ps5_ad_gdt.c', 'core/target/ps5/ps5_ad_ldt.c']          # ps5_netprobe.c is stubbed in ps5_shim_host.c (its own test: tests/ps5_netprobe_host.py)
STAGED_SOURCES += ['core/host/host_ft.c']                      # lkl_ft.h: ctl.c's function timers (docs/PS5_FN_TIMERS.md)


def run(cmd, **kwargs):
    return subprocess.run(cmd, capture_output=True, text=True, **kwargs)


def m1_audit(tmp):
    """The M1 object code may store only into td_retval[0], and must not call, jump out or relocate."""
    obj = tmp / 'entry_m1.o'
    build = run([CC, *[a for a in COMMON if a != '-g'], '-DPS5_CORE_STAGES=0', '-c', str(ROOT / 'core/target/ps5/entry_ps5.S'), '-o', str(obj)])
    if build.returncode:
        return ['build: ' + build.stderr]
    errors = []
    dump = run(['objdump', '-dr', '--no-show-raw-insn', str(obj)]).stdout
    stores = []
    for line in dump.splitlines():
        match = re.match(r'\s*[0-9a-f]+:\s+(\w+)\s+(.*)$', line)
        if not match:
            if line.strip().startswith(('R_X86_64', '\t')) or 'R_X86_64' in line:
                errors.append('relocation in M1 text: ' + line.strip())
            continue
        mnemonic, operands = match.groups()
        if mnemonic.startswith(('call', 'syscall', 'int', 'sysenter', 'lock', 'rep', 'xchg', 'push', 'pop')):
            if mnemonic != 'xchg' or '(' in operands:
                errors.append('forbidden instruction: ' + line.strip())
        last = operands.split(',')[-1].strip() if operands else ''
        if '(' in last and not mnemonic.startswith(('cmp', 'test', 'j', 'lea', 'nop')):
            stores.append(f'{mnemonic} {operands}')
    expected = [f'mov    %rax,0x{PS5_TD_RETVAL0:x}(%rdx)'] * 2
    normalized = [re.sub(r'\s+', ' ', s) for s in stores]
    if normalized != [re.sub(r'\s+', ' ', e) for e in expected]:
        errors.append(f'M1 text stores {stores}, expected exactly the two td_retval[0] stores')
    relocs = run(['readelf', '-r', str(obj)]).stdout
    if 'R_X86_64' in relocs:
        errors.append('M1 object has relocations')
    return errors


PS5_TD_RETVAL0 = 0x408


def main():
    out = Path(sys.argv[1]) if len(sys.argv) > 1 else None
    record = {'test': 'ps5_shim_host', 'results': []}
    ok = True
    gen = run([sys.executable, str(ROOT / 'tools/ps5-core-table-gen.py'), '--check'])
    record['results'].append({'name': 'bound table is current', 'exit': gen.returncode, 'output': gen.stderr})
    ok &= gen.returncode == 0
    with tempfile.TemporaryDirectory(prefix='ps5-shim-host-') as t:
        tmp = Path(t)
        audit = m1_audit(tmp)
        record['results'].append({'name': 'M1 object audit', 'errors': audit})
        ok &= not audit
        builds = {
            'm1': [CC, *COMMON, '-DPS5_CORE_STAGES=0', '-DPS5_SHIM_M1', str(ROOT / 'core/target/ps5/entry_ps5.S'),
                   str(ROOT / 'tests/ps5_shim_host.c'), '-o', str(tmp / 'm1')],
            'staged': [CC, *COMMON, '-DPS5_CORE_STAGES=1', *[str(ROOT / s) for s in STAGED_SOURCES],
                       str(ROOT / 'core/target/ps5/entry_ps5.S'), str(ROOT / 'tests/ps5_shim_host.c'), str(ROOT / 'tests/ps5_shim_stubs.c'), '-o', str(tmp / 'staged')],
            # stage 3 (BOOT + HALT) and the booted-core FINI over scripted fakes of the core's BOOT/HALT/host code
            'staged_boot': [CC, *COMMON, '-DPS5_CORE_STAGES=2', *[str(ROOT / s) for s in STAGED_SOURCES],
                            str(ROOT / 'core/target/ps5/entry_ps5.S'), str(ROOT / 'tests/ps5_shim_host.c'), str(ROOT / 'tests/ps5_shim_stubs.c'), '-o', str(tmp / 'staged_boot')],
        }
        builds['staged_i386off'] = [CC, *COMMON, '-ULKL_PS5_I386', '-DLKL_PS5_I386=0', '-DPS5_CORE_STAGES=1', *[str(ROOT / s) for s in STAGED_SOURCES],
                                    str(ROOT / 'core/target/ps5/entry_ps5.S'), str(ROOT / 'tests/ps5_shim_host.c'), str(ROOT / 'tests/ps5_shim_stubs.c'), '-o', str(tmp / 'staged_i386off')]
        builds['adapt'] = [CC, *COMMON, str(ROOT / 'core/target/ps5/ps5_adapt.c'), str(ROOT / 'tests/ps5_adapt_host.c'), '-o', str(tmp / 'adapt')]
        for name, cmd in builds.items():
            build = run(cmd)
            item = {'name': name, 'build_exit': build.returncode, 'build_output': build.stderr}
            if build.returncode == 0:
                try:
                    result = run([str(tmp / name)], timeout=60)
                    item.update(exit=result.returncode, timed_out=False, output=result.stdout + result.stderr)
                except subprocess.TimeoutExpired:
                    item.update(exit=None, timed_out=True)
            else:
                item.update(exit=None, timed_out=False)
            record['results'].append(item)
            ok &= item.get('exit') == 0
    for item in record['results']:
        print(item.get('output') or item.get('build_output') or item.get('errors') or '', end='')
        if item.get('exit') not in (0, None) or item.get('errors') or item.get('build_exit'):
            print(json.dumps(item))
    record['ok'] = ok
    if out:
        out.write_text(json.dumps(record, indent=2) + '\n')
    return 0 if ok else 1


if __name__ == '__main__':
    sys.exit(main())
