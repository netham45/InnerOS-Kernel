#!/usr/bin/env python3
"""Generate and inspect a real Linux ELF core inside an explicitly named LKL guest."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import resource
import shutil
import signal
import socket
import struct
import subprocess

GDB_COMMANDS = r'''
set pagination off
set confirm off
set auto-load off
info registers rip rsp r12 r13 fs_base gs_base
p/x $xmm0.v2_int64
thread apply all bt
python
import gdb, json, struct
r12 = int(gdb.parse_and_eval('$r12'))
r13 = int(gdb.parse_and_eval('$r13'))
rip = int(gdb.parse_and_eval('$rip'))
rsp = int(gdb.parse_and_eval('$rsp'))
assert r12 == 0x1122334455667788, hex(r12)
assert rip == int(gdb.parse_and_eval('&lkl_core_crash')), hex(rip)
assert 0 < rsp < 0x7ffffffff000, hex(rsp)
fp = [int(gdb.parse_and_eval('$xmm0.v2_int64[%d]' % i)) for i in (0, 1)]
assert fp == [0x0123456789abcdef, 0x0fedcba987654321], fp
memory = bytes(gdb.selected_inferior().read_memory(r13, 32))
assert struct.unpack_from('<Q', memory)[0] == 0x66778899aabbccdd, memory.hex()
assert memory[8:].split(b'\0', 1)[0] == b'lkl-core-anonymous-data', memory.hex()
backtrace = gdb.execute('bt', to_string=True)
assert 'main' in backtrace and ('crash_fixture' in backtrace or 'lkl_core_crash' in backtrace), backtrace
print('GDB_CORE_PROOF ' + json.dumps({'r12': hex(r12), 'rip': hex(rip), 'rsp': hex(rsp), 'xmm0': fp, 'anonymous_memory': memory.hex(), 'backtrace_verified': True}))
end
'''


def command(argv, directory, name, timeout=60):
    completed = subprocess.run(argv, text=True, capture_output=True, timeout=timeout)
    (directory / (name + '.stdout')).write_text(completed.stdout)
    (directory / (name + '.stderr')).write_text(completed.stderr)
    return {'argv': argv, 'exit_status': completed.returncode,
            'stdout': completed.stdout, 'stderr': completed.stderr}


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--expected-guest-hostname', required=True)
    parser.add_argument('--binary', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    directory = args.output.resolve()
    if socket.gethostname() != args.expected_guest_hostname or os.uname().release != '6.12.0':
        raise SystemExit('refusing to modify core_pattern outside the explicitly named LKL6.12 guest')
    if os.getuid() == 0:
        raise SystemExit('run the crash and debugger as the ordinary guest user; sudo is used only for core_pattern')
    directory.mkdir(mode=0o700, parents=True, exist_ok=True)
    if any(directory.glob('core.*')):
        raise SystemExit('refusing to reuse an output directory containing prior core files')
    binary = args.binary.resolve()
    result = {'schema_version': 1, 'hostname': socket.gethostname(),
              'uname': list(os.uname()), 'uid': os.getuid(), 'binary': str(binary),
              'qualified': False}
    changed = False
    previous = None
    previous_filter = None
    previous_limit = resource.getrlimit(resource.RLIMIT_CORE)
    try:
        gdb = shutil.which('gdb')
        if not gdb:
            raise RuntimeError('stock guest gdb package is required')
        previous = Path('/proc/sys/kernel/core_pattern').read_text().rstrip('\n')
        previous_filter = Path('/proc/self/coredump_filter').read_text()
        result['core_pattern_before'] = previous
        result['coredump_filter_before'] = previous_filter.strip()
        pattern = str(directory / 'core.%p')
        if len(pattern.encode()) >= 128 or '%' in str(directory):
            raise RuntimeError('output path does not fit an unambiguous Linux core_pattern')
        result['set_pattern'] = command(['sudo', '-n', 'sysctl', '-w',
                                         'kernel.core_pattern=' + pattern], directory, 'set-pattern')
        if result['set_pattern']['exit_status']:
            raise RuntimeError('could not set kernel.core_pattern')
        changed = True
        result['core_pattern_effective'] = Path('/proc/sys/kernel/core_pattern').read_text().strip()
        if result['core_pattern_effective'] != pattern:
            raise RuntimeError('effective core_pattern differs')
        Path('/proc/self/coredump_filter').write_text('0x33\n')
        result['coredump_filter_effective'] = Path('/proc/self/coredump_filter').read_text().strip()
        if int(result['coredump_filter_effective'], 16) != 0x33:
            raise RuntimeError('coredump_filter did not accept the normal anonymous/ELF-header filter')
        if previous_limit[1] == 0:
            raise RuntimeError('hard RLIMIT_CORE is zero')
        resource.setrlimit(resource.RLIMIT_CORE, (previous_limit[1], previous_limit[1]))
        result['rlimit_core_effective'] = list(resource.getrlimit(resource.RLIMIT_CORE))
        process = subprocess.Popen([str(binary)], cwd=directory,
                                   stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                                   stderr=subprocess.PIPE, text=True)
        try:
            stdout, stderr = process.communicate(timeout=60)
        except subprocess.TimeoutExpired:
            process.kill()
            stdout, stderr = process.communicate(timeout=10)
            result['crash_timed_out'] = True
        result['crash'] = {'pid': process.pid, 'exit_status': process.returncode,
                           'stdout': stdout, 'stderr': stderr}
        (directory / 'crash.stdout').write_text(stdout)
        (directory / 'crash.stderr').write_text(stderr)
        if result.get('crash_timed_out') or process.returncode != -signal.SIGSEGV:
            raise RuntimeError('fixture did not terminate with the expected SIGSEGV')
        core = directory / ('core.' + str(process.pid))
        with core.open('rb') as stream:
            header = stream.read(24)
            stream.seek(0)
            digest = hashlib.file_digest(stream, 'sha256').hexdigest()
        if header[:6] != b'\x7fELF\x02\x01' or struct.unpack_from('<HH', header, 16) != (4, 62):
            raise RuntimeError('generated file is not a little-endian x86-64 ELF core')
        result['core'] = {'path': str(core), 'bytes': core.stat().st_size, 'sha256': digest}
        with binary.open('rb') as stream:
            result['binary_sha256'] = hashlib.file_digest(stream, 'sha256').hexdigest()
        script = directory / 'verify.gdb'
        script.write_text(GDB_COMMANDS)
        result['gdb_version'] = command([gdb, '--version'], directory, 'gdb-version')
        result['gdb'] = command([gdb, '-q', '-nx', '-batch', '-x', str(script),
                                 str(binary), str(core)], directory, 'gdb', timeout=120)
        if result['gdb']['exit_status'] or 'GDB_CORE_PROOF ' not in result['gdb']['stdout']:
            raise RuntimeError('GDB did not verify register, FP, stack-memory and unwind data')
        result['qualified'] = True
    except Exception as error:
        result['error'] = str(error)
    finally:
        resource.setrlimit(resource.RLIMIT_CORE, previous_limit)
        if previous_filter is not None:
            Path('/proc/self/coredump_filter').write_text(hex(int(previous_filter.strip(), 16)) + '\n')
            result['coredump_filter_restored'] = Path('/proc/self/coredump_filter').read_text() == previous_filter
        if changed:
            result['restore_pattern'] = command(['sudo', '-n', 'sysctl', '-w',
                                                  'kernel.core_pattern=' + previous], directory, 'restore-pattern')
            result['core_pattern_after'] = Path('/proc/sys/kernel/core_pattern').read_text().rstrip('\n')
            if result['restore_pattern']['exit_status'] or result['core_pattern_after'] != previous:
                result['qualified'] = False
        if result.get('coredump_filter_restored') is False:
            result['qualified'] = False
        (directory / 'result.json').write_text(json.dumps(result, indent=2) + '\n')
        print(json.dumps(result, sort_keys=True))
    return 0 if result['qualified'] else 1


if __name__ == '__main__':
    raise SystemExit(main())
