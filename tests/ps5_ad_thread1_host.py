#!/usr/bin/env python3
"""Host test of core/target/ps5/ps5_ad_thread1.c (package thread1) plus its mutation check.

Builds tests/ps5_ad_thread1_host.c with the adapter and runs it; then applies each mutation below to a COPY of the adapter (or its header),
rebuilds and demands that the test FAILS (a mutant that still passes means the test does not pin that behaviour).  Exit 0 only when the pristine
build passes and every mutant is killed.  Scratch lives under build/ps5ad-thread1/.
"""
import os
from pathlib import Path
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
CC = os.environ.get('CORE_CC', 'gcc')
INC = ['-I' + str(ROOT / d) for d in ('core/include', 'core/entry', 'core/host', 'core/target/ps5', 'kernel/arch/lkl/include')]
FLAGS = ['-O1', '-std=gnu11', '-Wall', '-Wextra', '-Werror', '-DPS5_HOST_TEST=1', '-DLKL_TARGET_PS5=1']
SRC = ROOT / 'core/target/ps5/ps5_ad_thread1.c'
HDR = ROOT / 'core/target/ps5/ps5_ad_thread1.h'
TEST = ROOT / 'tests/ps5_ad_thread1_host.c'

# (name, file, old, new): `old` must occur exactly once
MUTANTS = [
    ('kern keeps stale TDP_KTHREAD', 'c', '*(volatile ps5_u32 *)((char *)td + PS5_TH1_TD_PFLAGS) &= ~PS5_TH1_TDP_KTHREAD;', '(void)td;'),
    ('kern uses the uncharged allocator', 'c', 'raw.thread_alloc_charged(pages)', 'raw.thread_alloc(pages)'),
    ('kern drops the page count', 'c', 'raw.thread_alloc_charged(pages)', 'raw.thread_alloc_charged(pages * 0)'),
    ('charge refusal is ENOMEM', 'c', 'return LKL_EPERM;', 'return LKL_ENOMEM;'),
    ('NULL allocation is EPERM', 'c', 'return LKL_ENOMEM;\n    }\n    /* A charged', 'return LKL_EPERM;\n    }\n    /* A charged'),
    ('limit compare is > not >=', 'c', 'PS5_TH1_PROC_NUMTHREADS) >= *raw.max_threads_per_proc', 'PS5_TH1_PROC_NUMTHREADS) > *raw.max_threads_per_proc'),
    ('limit check removed', 'c', 'if (*(volatile int *)((char *)p + PS5_TH1_PROC_NUMTHREADS) >= *raw.max_threads_per_proc) {', 'if (0) {'),
    ('limit errno is ENOMEM', 'c', 'return PS5_TH1_EPROCLIM;', 'return LKL_ENOMEM;'),
    ('uid pairing check removed', 'c', 'curp == 0 || *(volatile ps5_u32 *)((char *)curp + PS5_TH1_PROC_UIDCHARGE) !=', '0 && *(volatile ps5_u32 *)((char *)curp + PS5_TH1_PROC_UIDCHARGE) !='),
    ('result pointer not cleared', 'c', '    *newtd = 0;\n    if (p == 0) {', '    if (p == 0) {'),
    ('thread_alloc uses the charged allocator', 'c', 'return raw.thread_alloc(pages);', 'return raw.thread_alloc_charged(pages);'),
    ('thread_alloc drops pages', 'c', 'return raw.thread_alloc(pages);', 'return raw.thread_alloc(pages * 0);'),
    ('kern special-type guard removed', 'c', 'if (special_charge_proc(curp) || special_charge_proc(p)) {', 'if (0) {'),
    ('kern guards only the target process', 'c', 'special_charge_proc(curp) || special_charge_proc(p)', 'special_charge_proc(p)'),
    ('kern guards only the creator', 'c', 'special_charge_proc(curp) || special_charge_proc(p)', 'special_charge_proc(curp)'),
    ('thread_free special-type guard removed', 'c', 'KTHREAD) && special_charge_proc(p)) {', 'KTHREAD) && 0) {'),
    ('thread_free special guard ignores TDP_KTHREAD', 'c', '!(*(volatile ps5_u32 *)((char *)td + PS5_TH1_TD_PFLAGS) & PS5_TH1_TDP_KTHREAD) && special_charge_proc(p)', 'special_charge_proc(p)'),
    ('wrong info type constant', 'h', '#define PS5_TH1_INFO_TYPE_SPECIAL   0x2000100u', '#define PS5_TH1_INFO_TYPE_SPECIAL   0x2000101u'),
    ('wrong info offset', 'h', '#define PS5_TH1_PROC_INFO           0x578u', '#define PS5_TH1_PROC_INFO           0x570u'),
    ('thread_free without the owner guard', 'c', 'td == 0 || (p = td_proc(td)) == 0', 'td == 0 || ((p = td_proc(td)), 0)'),
    ('thread_free never calls Sony', 'c', '    raw.thread_free(td);', '    (void)raw;'),
    ('thread_link arguments swapped', 'c', 'raw.thread_link(td, p);', 'raw.thread_link(p, td);'),
    ('thread_cow_get arguments swapped', 'c', 'raw.thread_cow_get(newtd, td);', 'raw.thread_cow_get(td, newtd);'),
    ('thread_lock arguments reordered', 'c', 'raw.thread_lock_flags(td, opts, file, line);', 'raw.thread_lock_flags(td, line, file, opts);'),
    ('install forgets thread_cow_get', 'c', '    PS5_TH1_STORE(imp, thread_cow_get);\n', ''),
    ('bind: wrong charged offset', 'h', '#define PS5_TH1_RAW_THREAD_ALLOC_CHARGED 0xb88c20ull', '#define PS5_TH1_RAW_THREAD_ALLOC_CHARGED 0xb88c10ull'),
    ('bind: wrong max_threads offset', 'h', '#define PS5_TH1_RAW_MAX_THREADS     0x1a9e1b8ull', '#define PS5_TH1_RAW_MAX_THREADS     0x1a9e1b0ull'),
    ('wrong td_pflags offset', 'h', '#define PS5_TH1_TD_PFLAGS           0xecu', '#define PS5_TH1_TD_PFLAGS           0xe8u'),
    ('wrong p_numthreads offset', 'h', '#define PS5_TH1_PROC_NUMTHREADS     0xb40u', '#define PS5_TH1_PROC_NUMTHREADS     0xb44u'),
    ('wrong uid word offset', 'h', '#define PS5_TH1_PROC_UIDCHARGE      0x5c4u', '#define PS5_TH1_PROC_UIDCHARGE      0x5c0u'),
    ('wrong EPROCLIM', 'h', '#define PS5_TH1_EPROCLIM            67', '#define PS5_TH1_EPROCLIM            68'),
]


def build_run(tmp, name, src_text, hdr_text):
    d = Path(tmp) / name
    d.mkdir()
    (d / 'ps5_ad_thread1.c').write_text(src_text)
    (d / 'ps5_ad_thread1.h').write_text(hdr_text)
    exe = d / 'host'
    build = subprocess.run([CC, *FLAGS, '-I' + str(d), *INC, str(d / 'ps5_ad_thread1.c'), str(TEST), '-o', str(exe)], capture_output=True, text=True)
    if build.returncode:
        return None, build.stderr
    run = subprocess.run([str(exe)], capture_output=True, text=True, timeout=60)
    return run.returncode, run.stdout + run.stderr


def main():
    src, hdr = SRC.read_text(), HDR.read_text()
    scratch = ROOT / 'build/ps5ad-thread1'
    scratch.mkdir(parents=True, exist_ok=True)
    ok = True
    with tempfile.TemporaryDirectory(prefix='run-', dir=scratch) as tmp:
        code, out = build_run(tmp, 'pristine', src, hdr)
        print(out, end='')
        if code != 0:
            print('FAIL: pristine adapter does not pass (exit %s)' % code)
            return 1
        for n, (name, where, old, new) in enumerate(MUTANTS):
            text = src if where == 'c' else hdr
            if text.count(old) != 1:
                print('FAIL: mutant %r: pattern occurs %d times' % (name, text.count(old)))
                ok = False
                continue
            mutated = text.replace(old, new, 1)
            code, out = build_run(tmp, 'm%d' % n, mutated if where == 'c' else src, mutated if where == 'h' else hdr)
            if code is None:
                print('FAIL: mutant %r does not compile (not a valid mutant):\n%s' % (name, out))
                ok = False
            elif code == 0:
                print('FAIL: mutant %r SURVIVED' % name)
                ok = False
            else:
                print('killed: %s' % name)
    print('ps5_ad_thread1 mutation check: %s' % ('ok' if ok else 'FAILED'))
    return 0 if ok else 1


if __name__ == '__main__':
    sys.exit(main())
