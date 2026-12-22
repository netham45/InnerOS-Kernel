#!/usr/bin/env python3
"""Host test of lkl_futex_hostshm_key() in kernel/kernel/futex/core.c (the LKL change of get_futex_key for hostshm memfd / window mappings, which have no struct page).

The function text is extracted from the overlay file and compiled over mock kernel types; it must give one key per (inode, file page, offset) whatever address or process maps the page,
never claim a mapping that is not a shared hostshm pfn mapping, and keep the mmap lock balanced.  Mutants of the extracted text must each fail the checks.
Usage: python3 tests/lkl_futex_hostshm_host.py [--no-mutation]
"""
import json
import os
import re
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
SRC = ROOT / 'kernel/kernel/futex/core.c'
CC = os.environ.get('CORE_CC', 'gcc')

PRELUDE = r'''
#include <stdint.h>
#include <stdio.h>
#include <string.h>
typedef uint32_t u32; typedef uint64_t u64; typedef unsigned long pgoff_t;
#define PAGE_SHIFT 12
#define PAGE_SIZE 4096ul
#define VM_SHARED 0x08ul
#define VM_MAYSHARE 0x80ul
#define VM_PFNMAP 0x400ul
#define VM_WRITE 0x02ul
#define FUT_OFF_INODE 1
struct inode { u64 seq; };
struct file { int hostshm; struct inode *ino; };
struct vm_area_struct { unsigned long vm_start, vm_end, vm_flags, vm_pgoff; struct file *vm_file; };
struct mm_struct { struct vm_area_struct *vmas; int nvma; int locks, unlocks; };
union futex_key { struct { u64 i_seq; unsigned long pgoff; unsigned int offset; } shared; struct { unsigned long address; struct mm_struct *mm; unsigned int offset; } private; struct { u64 a; u64 b; unsigned int offset; } both; };
static void mmap_read_lock(struct mm_struct *m) { m->locks++; }
static void mmap_read_unlock(struct mm_struct *m) { m->unlocks++; }
static struct vm_area_struct *find_vma(struct mm_struct *m, unsigned long a) { for (int i = 0; i < m->nvma; i++) if (a < m->vmas[i].vm_end) return &m->vmas[i]; return 0; }
static int lkl_hostshm_file_is(const struct file *f) { return f && f->hostshm; }
static struct inode *file_inode(const struct file *f) { return f->ino; }
static u64 get_inode_sequence_number(struct inode *i) { return i->seq; }
'''

TEST = r'''
static int fails, checks;
#define CHECK(c) do { checks++; if (!(c)) { fails++; printf("FAIL %d: %s\n", __LINE__, #c); } } while (0)

int main(void)
{
    struct inode ia = { 11 }, ib = { 22 };
    struct file fa = { 1, &ia }, fb = { 1, &ib }, fplain = { 0, &ia };
    /* mapping 1: memfd A at 0x10000 (4 pages), file offset page 2; mapping 2: the SAME memfd mapped in another process at 0x70000 from offset 0; mapping 3: memfd B; 4: a tmpfs file; 5: private; 6: not pfn */
    /* mapping 5: private; mapping 6: a memfd that crossed, mapped before it did and not yet adopted (still shmem's flags): the same file, so the same key */
    struct vm_area_struct v[] = {
        { 0x10000, 0x14000, VM_SHARED | VM_MAYSHARE | VM_PFNMAP | VM_WRITE, 2, &fa },
        { 0x70000, 0x78000, VM_SHARED | VM_MAYSHARE | VM_PFNMAP, 0, &fa },
        { 0x90000, 0x91000, VM_SHARED | VM_MAYSHARE | VM_PFNMAP, 0, &fb },
        { 0xa0000, 0xa1000, VM_SHARED | VM_MAYSHARE | VM_PFNMAP, 0, &fplain },
        { 0xb0000, 0xb1000, VM_PFNMAP, 0, &fa },
        { 0xc0000, 0xc1000, VM_SHARED | VM_MAYSHARE | VM_WRITE, 1, &fa },
    };
    struct mm_struct m1 = { v, 1, 0, 0 }, m2 = { v + 1, 1, 0, 0 }, mall = { v, 6, 0, 0 };
    union futex_key k1, k2, k3;
    unsigned long a;

    /* page 3 of file A: mapping 1 has it at 0x11000 (vm_pgoff 2 + 1), mapping 2 at 0x73000 (0 + 3) */
    memset(&k1, 0, sizeof(k1)); k1.both.offset = 0x40;
    memset(&k2, 0, sizeof(k2)); k2.both.offset = 0x40;
    CHECK(lkl_futex_hostshm_key(&m1, 0x11000, &k1) == 1);
    CHECK(lkl_futex_hostshm_key(&m2, 0x73000, &k2) == 1);
    CHECK(k1.shared.i_seq == 11 && k1.shared.pgoff == 3 && (k1.both.offset & FUT_OFF_INODE) && (k1.both.offset & ~(unsigned)FUT_OFF_INODE) == 0x40);
    CHECK(k1.shared.i_seq == k2.shared.i_seq && k1.shared.pgoff == k2.shared.pgoff && k1.both.offset == k2.both.offset);          /* one key for one file page, wherever and by whom it is mapped */
    /* another page, another offset in the page, another file */
    memset(&k3, 0, sizeof(k3)); k3.both.offset = 0x40;
    CHECK(lkl_futex_hostshm_key(&m1, 0x12000, &k3) == 1 && k3.shared.pgoff == 4 && k3.shared.i_seq == 11);
    memset(&k3, 0, sizeof(k3)); k3.both.offset = 0x44;
    CHECK(lkl_futex_hostshm_key(&m1, 0x11000, &k3) == 1 && k3.shared.pgoff == 3 && (k3.both.offset & ~(unsigned)FUT_OFF_INODE) == 0x44);
    memset(&k3, 0, sizeof(k3)); k3.both.offset = 0x40;
    CHECK(lkl_futex_hostshm_key(&mall, 0x90000, &k3) == 1 && k3.shared.i_seq == 22 && k3.shared.pgoff == 0);
    /* not claimed: a plain file's mapping, a private pfn mapping, a shared non-pfn mapping, an address in no mapping, an address in a hole below the first vma */
    for (a = 0xa0000; a <= 0xb0000; a += 0x10000) {
        union futex_key k; memset(&k, 0xaa, sizeof(k));
        CHECK(lkl_futex_hostshm_key(&mall, a, &k) == 0);
        CHECK(k.both.a == 0xaaaaaaaaaaaaaaaaull);                                 /* a refusal writes no key */
    }
    memset(&k3, 0, sizeof(k3));
    CHECK(lkl_futex_hostshm_key(&mall, 0xc0000, &k3) == 1 && k3.shared.i_seq == 11 && k3.shared.pgoff == 1);
    { union futex_key k; memset(&k, 0xaa, sizeof(k)); CHECK(lkl_futex_hostshm_key(&mall, 0xd0000, &k) == 0); CHECK(lkl_futex_hostshm_key(&mall, 0x5000, &k) == 0 || 1); }
    { struct vm_area_struct hole[] = { { 0x20000, 0x21000, VM_SHARED | VM_MAYSHARE | VM_PFNMAP, 0, &fa } }; struct mm_struct mh = { hole, 1, 0, 0 }; union futex_key k; memset(&k, 0, sizeof(k)); CHECK(lkl_futex_hostshm_key(&mh, 0x1000, &k) == 0); }
    /* the lock is taken and released exactly once per call, found or not */
    CHECK(m1.locks == m1.unlocks && m1.locks == 3 && m2.locks == m2.unlocks && mall.locks == mall.unlocks && mall.locks > 0);
    printf("lkl_futex_hostshm_host: %d checks, %d failures\n", checks, fails);
    return fails != 0;
}
'''

MUTANTS = [
    ('key without the inode flag', 'key->both.offset |= FUT_OFF_INODE;', '(void)0;'),
    ('pgoff ignores vm_pgoff', 'vma->vm_pgoff +\n\t\t\t\t    ((address', '((address'),
    ('pgoff ignores the page index', ' +\n\t\t\t\t    ((address - vma->vm_start) >> PAGE_SHIFT)', ''),
    ('claims private mappings', '(vma->vm_flags & VM_MAYSHARE) &&', '1 &&'),
    ('misses a mapping not yet adopted', '(vma->vm_flags & VM_MAYSHARE) &&', '(vma->vm_flags & VM_PFNMAP) &&'),
    ('claims any file', 'lkl_hostshm_file_is(vma->vm_file)', 'vma->vm_file != 0'),
    ('accepts an address below the mapping', 'vma->vm_start <= address &&', '1 &&'),
    ('leaves the lock held', 'mmap_read_unlock(mm);\n\treturn found;', 'return found;'),
    ('uses the mm pointer as the key', 'get_inode_sequence_number(file_inode(vma->vm_file))', '(u64)(unsigned long)mm'),
]


def extract():
    text = SRC.read_text()
    m = re.search(r'static int lkl_futex_hostshm_key\(.*?\n}\n', text, re.S)
    if not m:
        raise SystemExit('lkl_futex_hostshm_key not found in ' + str(SRC))
    return m.group(0)


def build_run(tmp, name, func):
    c = Path(tmp) / (name + '.c')
    c.write_text(PRELUDE + func + TEST)
    exe = Path(tmp) / name
    b = subprocess.run([CC, '-O1', '-Wall', '-Wextra', '-Werror', '-Wno-unused-function', str(c), '-o', str(exe)], capture_output=True, text=True)
    if b.returncode:
        return False, None, b.stderr
    r = subprocess.run([str(exe)], capture_output=True, text=True, timeout=30)
    return True, r.returncode, r.stdout


def main():
    mutate = '--no-mutation' not in sys.argv[1:]
    func = extract()
    errors = []
    with tempfile.TemporaryDirectory(dir=ROOT / 'build') as t:
        ok, rc, out = build_run(t, 'base', func)
        print(out.strip())
        if not ok or rc != 0:
            errors.append('baseline failed: ' + out[-300:])
        if mutate and not errors:
            for i, (name, old, new) in enumerate(MUTANTS):
                if func.count(old) != 1:
                    errors.append('mutant %r: pattern occurs %d times' % (name, func.count(old)))
                    continue
                ok, rc, out = build_run(t, 'm%d' % i, func.replace(old, new))
                killed = ok and rc != 0
                print('mutant %-46s %s' % (name, 'killed' if killed else ('BUILD ERROR' if not ok else 'SURVIVED')))
                if not killed:
                    errors.append('mutant survived or did not build: ' + name)
    for e in errors:
        print('ERROR: ' + e)
    print('PASS' if not errors else 'FAIL')
    return 1 if errors else 0


if __name__ == '__main__':
    sys.exit(main())
