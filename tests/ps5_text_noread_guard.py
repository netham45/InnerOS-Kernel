#!/usr/bin/env python3
"""Guard: the core never LOADS through a Sony kernel-text virtual address (docs/PS5_FIRST_CORE_RUN.md "Stage-2 hang by elimination").

Evidence (console, 2026-11-21): the two blobs whose stage 2 read bytes at text+offset (g0: four prologue reads in ps5_ad_gdt/ldt_bind; m3bint11 R2:
three 24-byte signature loops in ps5_pri_bind) never returned from the loader's INIT+PREPARE call (core-504-before, then silence); every blob that
only EXECUTES or merely prints those addresses (R3b and its ELEVATE session, Z5, the control, R1) returned.  Text may be called through a cast function
pointer or printed; it must not be dereferenced.  The loader-provided reader (env->rd8/rd32/rd64 in ps5_cfi*.c) is the supported way to read the kernel image and ran on the console in every blob; it is not what failed.
This check is static.  STRICT files (the two failing sites, ps5_pri.c, ps5_ad_gdt.c, ps5_ad_ldt.c): every expression `text_base + X` / `<x>->text + X` / `kernel_text + X` in
core/target/ps5 must be (a) the operand of a cast to a function pointer, (b) an argument of lkl_printf / LU(), or (c) a plain address stored in a
function-pointer variable; anything else fails.  EVERYWHERE in core/target/ps5: no memcmp/memcpy/dereference of a cast data pointer built from a text-relative address.
Usage: ps5_text_noread_guard.py [--selftest]
"""
import glob, os, re, sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
EXPR = re.compile(r'\b(?:text_base|kernel_text|\w+->text|\w+\.text)\s*\+\s*[A-Za-z0-9_()]+')
FNCAST = re.compile(r'\(\s*(?:\w[\w\s\*]*)?\(\s*\*\s*\)\s*\([^)]*\)\s*\)\s*(?:\(\s*unsigned long\s*\)\s*)?\(?\s*$')


def bad_uses(src):
    bad = []
    for n, line in enumerate(src.splitlines(), 1):
        for m in EXPR.finditer(line):
            pre = line[:m.start()]
            if 'lkl_printf' in line or 'LU(' in pre[-4:] or re.search(r'LU\($', pre):
                continue
            if re.search(r'\(\s*\*\s*\)\s*\([^)]*\)\s*\)\s*(?:\(\s*unsigned long\s*\)\s*)?\(?\s*$', pre):
                continue                      # cast to a function pointer
            if re.search(r'^\s*#\s*define\b', line):
                continue
            bad.append((n, line.strip()))
    return bad


STRICT = ('ps5_pri.c', 'ps5_cpu.inc', 'ps5_ad_gdt.c', 'ps5_ad_ldt.c')
DEREF = re.compile(r'(?:\*\s*\(\s*(?:const\s+)?(?:volatile\s+)?(?:unsigned\s+)?(?:char|short|int|long|ps5_u\d+|uint\d+_t)[^)]*\*\s*\)\s*\(?\s*(?:text_base|kernel_text|\w+->text)|mem(?:cmp|cpy)\s*\([^;]*(?:text_base|kernel_text|\w+->text)\s*\+)')


def deref_uses(src):
    return [(n, l.strip()) for n, l in enumerate(src.splitlines(), 1) if DEREF.search(l)]


def selftest():
    ok = ['x = (void (*)(void *, unsigned))(unsigned long)(text_base + PS5_RAW);',
          'lkl_printf("%llx", LU(text_base + PS5_RAW));',
          'r.fget = (int (*)(void *, int, void **, int))(b->text + PS5_RAW_FGET);']
    bad = ['v = *(const unsigned char *)(text_base + PS5_RAW);', 'if (memcmp((void *)(text_base + X), sig, 24)) return;',
           'p = (const unsigned char *)(b->text + X);']
    for s in ok:
        assert not bad_uses(s), s
    for s in bad:
        assert bad_uses(s), s
    assert deref_uses('v = *(const unsigned char *)(text_base + X);')
    assert deref_uses('if (memcmp((void *)(text_base + X), sig, 24)) return;')
    assert not deref_uses('x = (void (*)(void *, unsigned))(unsigned long)(text_base + PS5_RAW);')
    print('selftest ok')


def main():
    if '--selftest' in sys.argv:
        selftest()
    files = sorted(glob.glob(os.path.join(ROOT, 'core/target/ps5/*.c')) + glob.glob(os.path.join(ROOT, 'core/target/ps5/*.h')) + glob.glob(os.path.join(ROOT, 'core/target/ps5/*.inc')))
    fails = 0
    checks = 0
    for f in files:
        src = open(f, errors='replace').read()
        checks += 1
        for n, l in deref_uses(src) + (bad_uses(src) if os.path.basename(f) in STRICT else []):
            print('%s:%d: load through a kernel-text address? %s' % (os.path.relpath(f, ROOT), n, l))
            fails += 1
    print('{"test":"ps5_text_noread_guard","checks":%d,"failures":%d}' % (checks, fails))
    sys.exit(1 if fails else 0)


main()
