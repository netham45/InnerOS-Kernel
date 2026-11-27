#!/usr/bin/env python3
"""FreeBSD-codegen regression of the PS5 memory port (docs/PS5_PORT_PLAN.md 5.5, docs/PS5_QUARTET_DESIGN.md 5).

  --core            compile core/mm/mm_proj.c from `git show HEAD` and from the working tree with the FreeBSD CORE_CFLAGS and require identical code
                    (text, relocations, .rodata, .data) -- the PS5 / quartet-shim hooks must fold away on the 4 KiB targets;
  --kernel B C      compare the objects of two kernel-resident builds (B = baseline of the unmodified overlay, C = candidate with CONFIG_LKL_EXT_USER_QUARTET off):
                    every object in --objects (default: kernel/mm/*.o that the port can touch and arch/lkl/kernel/ext_user/*.o) must have identical
                    disassembly (objdump -dr, no raw bytes), .rodata and .data contents; debug sections and path strings are ignored.

Exit status 0 = identical.  Prints one line per object.
"""
import argparse
import hashlib
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
DEFAULT_OBJECTS = ['mm/memory.o', 'mm/filemap.o', 'mm/readahead.o', 'mm/shmem.o', 'mm/mmap.o', 'mm/mprotect.o', 'mm/mremap.o', 'mm/migrate.o',
                   'mm/compaction.o', 'mm/page_alloc.o', 'mm/vmalloc.o', 'mm/gup.o', 'mm/madvise.o', 'mm/rmap.o', 'mm/lkl_quartet.o',
                   'arch/lkl/kernel/ext_user/built-in.a']
CORE_FLAGS = ['-O2', '-std=gnu11', '-ffreestanding', '-fno-builtin', '-fno-tree-loop-distribute-patterns', '-fno-stack-protector', '-fvisibility=hidden',
              '-fPIC', '-mno-red-zone', '-mno-mmx', '-mno-sse', '-mno-sse2', '-mno-avx', '-msoft-float', '-fno-asynchronous-unwind-tables',
              '-fno-unwind-tables', '-DLKL_CORE_TEST=0'] + ['-I' + str(ROOT / d) for d in ('core/include', 'core/host', 'core/dev', 'core/vec', 'core/mm', 'core/proc',
                                                                                        'core/net', 'core/frame', 'core/console', 'core/bridge', 'kernel/arch/lkl/include')]


def sh(*cmd, **kw):
    return subprocess.run(cmd, check=True, capture_output=True, text=True, **kw).stdout


def dump(obj):
    text = sh('objdump', '-d', '-r', '--no-show-raw-insn', str(obj)).splitlines()[3:]     # drop the file-name header
    sections = {}
    for name in ('.rodata', '.data', '.rodata.str1.1', '.rodata.str1.8', '.data.rel.ro'):
        try:
            out = sh('objdump', '-s', '-j', name, str(obj)).splitlines()[4:]
        except subprocess.CalledProcessError:
            continue
        sections[name] = hashlib.sha256('\n'.join(out).encode()).hexdigest()
    return '\n'.join(text), sections


def compare(a, b, label):
    ta, sa = dump(a)
    tb, sb = dump(b)
    same = ta == tb and sa == sb
    print(('IDENTICAL ' if same else 'DIFFERENT ') + label)
    return same


def core_mode():
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        head = tmp / 'mm_proj_head.c'
        head.write_text(sh('git', '-C', str(ROOT), 'show', 'HEAD:core/mm/mm_proj.c'))
        sh('gcc', *CORE_FLAGS, '-I' + str(ROOT / 'core/mm'), '-c', str(head), '-o', str(tmp / 'head.o'))
        sh('gcc', *CORE_FLAGS, '-c', str(ROOT / 'core/mm/mm_proj.c'), '-o', str(tmp / 'new.o'))
        return compare(tmp / 'head.o', tmp / 'new.o', 'core/mm/mm_proj.o (FreeBSD flags, HEAD vs working tree)')


def kernel_mode(base, cand, objects):
    ok = True
    for name in objects:
        a, b = Path(base) / name, Path(cand) / name
        if not a.exists() and not b.exists():
            print('SKIPPED   ' + name + ' (absent in both)')
            continue
        if a.exists() != b.exists():
            print('DIFFERENT %s (present in only one build)' % name)
            ok = False
            continue
        ok &= compare(a, b, name)
    return ok


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--core', action='store_true')
    ap.add_argument('--kernel', nargs=2, metavar=('BASELINE_BUILD', 'CANDIDATE_BUILD'))
    ap.add_argument('--objects', nargs='*', default=DEFAULT_OBJECTS)
    args = ap.parse_args()
    ok = True
    if args.core:
        ok &= core_mode()
    if args.kernel:
        ok &= kernel_mode(args.kernel[0], args.kernel[1], args.objects)
    if not args.core and not args.kernel:
        ap.error('nothing to do')
    print('ps5_freebsd_objdiff_host: %s' % ('identical' if ok else 'DIFFERENT'))
    return 0 if ok else 1


if __name__ == '__main__':
    sys.exit(main())
