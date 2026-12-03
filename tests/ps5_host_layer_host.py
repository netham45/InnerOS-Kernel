#!/usr/bin/env python3
"""Build and run tests/ps5_host_layer_host.c: the real core/host memory code over the real PS5 adapters over a Sony-semantics allocator/pmap model.

Usage: tests/ps5_host_layer_host.py [--tsan] [--asan]; writes build/ps5-host-layer/result.json and prints it.  Exit 0 only when every check passed with no model violation.
"""
import argparse
import json
import os
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
OUT = os.path.join(ROOT, 'build', 'ps5-host-layer')
HOST = os.path.join(ROOT, 'core', 'host')
SRC = ['host.c', 'host_wait.c', 'host_mw.c', 'host_sem.c', 'host_mutex.c', 'host_dead.c', 'host_thread.c', 'host_tls.c', 'host_timer.c', 'host_mem.c', 'host_log.c',
       'host_str.c', 'host_ops.c', 'host_stack.c', 'host_obj.c', 'host_ft.c', 'host_jmp.S']


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--tsan', action='store_true')
    ap.add_argument('--asan', action='store_true')
    ap.add_argument('--timeout', type=int, default=150)
    a = ap.parse_args()
    os.makedirs(OUT, exist_ok=True)
    exe = os.path.join(OUT, 'ps5_host_layer_host' + ('_tsan' if a.tsan else '') + ('_asan' if a.asan else ''))
    cc = ['gcc', '-O1', '-g', '-pthread', '-Wall', '-Wextra', '-Wno-unused-parameter', '-Wno-unused-function', '-DLKL_HOST_TEST', '-DLKL_CORE_TEST=1', '-DLKL_TARGET_PS5=1',
          '-DPS5_HOST_TEST=1', '-std=gnu11', '-I' + HOST, '-I' + os.path.join(ROOT, 'core', 'include'), '-I' + os.path.join(ROOT, 'core', 'entry'),
          '-I' + os.path.join(ROOT, 'core', 'target', 'ps5'), '-I' + os.path.join(ROOT, 'tests'), '-I' + os.path.join(ROOT, 'kernel', 'arch', 'lkl', 'include')]
    if a.tsan:
        cc.append('-fsanitize=thread')
    if a.asan:
        cc.append('-fsanitize=address')
    target = os.path.join(ROOT, 'core', 'target', 'ps5')
    cc += [os.path.join(ROOT, 'tests', 'ps5_host_layer_host.c'),
           os.path.join(target, 'ps5_fw.c'), os.path.join(target, 'ps5_adapt.c'), os.path.join(target, 'ps5_mem.c')]
    cc += [os.path.join(HOST, s) for s in SRC] + ['-o', exe]
    b = subprocess.run(cc, capture_output=True, text=True)
    rec = {'test': 'ps5_host_layer_host', 'build_exit': b.returncode, 'build_stderr': b.stderr[-3000:]}
    if b.returncode == 0:
        with tempfile.TemporaryDirectory(prefix='ps5-host-layer-fw-') as tmp:
            table = os.path.join(tmp, 'golden.bin')
            generated = subprocess.run([sys.executable, os.path.join(ROOT, 'tools', 'ps5-fw-table-gen.py'),
                                        '--check', '--golden-table', table], capture_output=True, text=True)
            if generated.returncode:
                rec.update(exit=generated.returncode, table_error=generated.stderr)
            else:
                cmd = ['setarch', '-R', exe] if a.tsan else [exe]
                env = dict(os.environ, PS5_FW_GOLDEN_TABLE=table)
                try:
                    r = subprocess.run(cmd, capture_output=True, text=True, timeout=a.timeout, env=env)
                    rec.update(exit=r.returncode, timed_out=False, stdout=r.stdout.strip().splitlines()[-1:],
                               stderr_tail=r.stderr.strip().splitlines()[-8:])
                except subprocess.TimeoutExpired:
                    rec.update(exit=-9, timed_out=True)
    rec['ok'] = b.returncode == 0 and rec.get('exit') == 0 and not rec.get('timed_out')
    with open(os.path.join(OUT, 'result.json'), 'w') as f:
        json.dump(rec, f, indent=1)
    print(json.dumps(rec))
    return 0 if rec['ok'] else 1


if __name__ == '__main__':
    sys.exit(main())
