#!/usr/bin/env python3
"""Compile kernel/arch/lkl/include/asm/lkl_quartet_place.h and check the quartet placement colour policy.

A mapped page's VA slot ((va >> 12) & 3) must equal the colour of the page backing it.  Regular files back vma page k with page-cache index
pgoff + k; a device node (DRM GEM, g23 Xorg SIGBUS) backs it with object page k after the driver rebases its fake mmap offset to 0, so it must
start at colour 0.  Usage: tests/lkl_quartet_place_host.py"""
import json
import subprocess
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
C = r'''
#include <stdbool.h>
#include <stdio.h>
#define __KERNEL__ 1
struct inode { unsigned int i_mode; };
struct file { struct inode *inode; };
static struct inode *file_inode(struct file *f) { return f->inode; }
#define S_ISREG(m) (((m) & 0170000) == 0100000)
#include "asm/lkl_quartet_place.h"
#define SIZE 0x4000UL
static unsigned long place(unsigned long cursor, unsigned long off) { return cursor + ((off - cursor) & (SIZE - 1)); }
int main(void)
{
	/* DRM_FILE_PAGE_OFFSET_START (0x100000 4K pages) plus a few BOs of odd page counts (2025-page dumb buffer, 4-page cursor, ...) */
	static const unsigned long fake[] = { 0x100000, 0x100001, 0x1007e9, 0x1007ed, 0x100f51, 0x100002, 0x100003 };
	unsigned long dev_bad = 0, file_bad = 0, anon_bad = 0, i, k;
	int fail = 0;
	for (i = 0; i < sizeof fake / sizeof fake[0]; i++) {
		unsigned long dev = lkl_quartet_place_pgoff(true, false, fake[i]);
		unsigned long reg = lkl_quartet_place_pgoff(true, true, fake[i]);
		unsigned long start;
		if (dev != 0) { printf("device pgoff %#lx -> %#lx (want 0)\n", fake[i], dev); fail = 1; }
		if (reg != fake[i]) { printf("regular pgoff %#lx -> %#lx\n", fake[i], reg); fail = 1; }
		start = place(0x7f0000001000UL, dev << 12);	/* a hole that is not granule aligned */
		for (k = 0; k < 2025; k++)
			if (((start >> 12) + k) % 4 != k % 4) { dev_bad++; break; }
		start = place(0x7f0000002000UL, reg << 12);
		for (k = 0; k < 64; k++)
			if (((start >> 12) + k) % 4 != (fake[i] + k) % 4) { file_bad++; break; }
		/* the old policy: align by the fake offset */
		start = place(0x7f0000001000UL, fake[i] << 12);
		for (k = 0; k < 2025; k++)
			if (((start >> 12) + k) % 4 != k % 4) { anon_bad++; break; }
	}
	if (lkl_quartet_place_pgoff(false, false, 0x1234) != 0) { puts("anonymous shared must use colour 0"); fail = 1; }
	if (lkl_quartet_place_pgoff(false, true, 0x1234) != 0) { puts("no file must use colour 0"); fail = 1; }
	/* the shared-alignment tests in do_mmap / mremap use the same rule as the placement: what the placement returns must pass them */
	{
		struct inode chr = { 0020000 | 0666 }, reg = { 0100000 | 0644 };
		struct file devf = { &chr }, regf = { &reg };
		for (i = 0; i < sizeof fake / sizeof fake[0]; i++) {
			unsigned long dev_addr = place(0x7f0000001000UL, lkl_quartet_file_pgoff(&devf, fake[i]) << 12);
			unsigned long reg_addr = place(0x7f0000001000UL, lkl_quartet_file_pgoff(&regf, fake[i]) << 12);
			if (((dev_addr >> 12) - lkl_quartet_file_pgoff(&devf, fake[i])) & 3) { printf("do_mmap check rejects device placement %#lx\n", fake[i]); fail = 1; }
			if (((reg_addr >> 12) - lkl_quartet_file_pgoff(&regf, fake[i])) & 3) { printf("do_mmap check rejects regular placement %#lx\n", fake[i]); fail = 1; }
			/* a partial mremap move: object page 5 of a device mapping must land on colour 1, a regular file's on colour (pgoff + 5) */
			if (((lkl_quartet_file_pgoff(&devf, fake[i]) + 5) & 3) != 1) { puts("device mremap colour"); fail = 1; }
			if (((lkl_quartet_file_pgoff(&regf, fake[i]) + 5) & 3) != ((fake[i] + 5) & 3)) { puts("regular mremap colour"); fail = 1; }
		}
		if (lkl_quartet_file_pgoff(0, 0x1234) != 0) { puts("null file"); fail = 1; }
	}
	/* whole-granule reservation: a model top-down first-fit allocator (the shape of vm_unmapped_area; the old anonymous placement was unaligned and len-only): no two placed mappings may share a 16 KiB granule,
	 * every mapping's slot colour is right, and the old (len-only) policy does share granules (a hostshm window page and the next anonymous mmap). */
	{
		struct { unsigned long s, e; } v[4096];
		unsigned long rnd = 12345, n, shared_new = 0, shared_old = 0, wrong = 0;
		for (int policy = 0; policy < 2; policy++) {
			n = 0;
			unsigned long top = 0x7fff00000000UL;
			for (int it = 0; it < 3000; it++) {
				rnd = rnd * 6364136223846793005UL + 1442695040888963407UL;
				unsigned long len = (((rnd >> 33) % 40) + 1) << 12;
				unsigned long col = ((rnd >> 20) & 1) ? ((rnd >> 40) & 3) : 0;
				unsigned long res = policy ? lkl_quartet_reserve_len(len, col, 4096, SIZE) : len;
				unsigned long best = 0;
				/* top-down: the highest aligned gap below `top` that fits `res`; holes come from the random unmaps */
				unsigned long cand = policy ? (top - res) & ~(SIZE - 1) : top - res;
				for (;;) {
					int hit = 0;
					for (unsigned long q = 0; q < n; q++)
						if (v[q].e > cand && v[q].s < cand + res) { hit = 1; cand = policy ? (v[q].s - res) & ~(SIZE - 1) : v[q].s - res; break; }
					if (!hit) { best = cand; break; }
				}
				unsigned long start = best + (policy ? col << 12 : 0);
				if (!policy) start = best;	/* old policy: no head/tail reservation (colour not modelled) */
				if (policy && (((start >> 12) & 3) != col)) wrong++;
				v[n].s = start; v[n].e = start + len; n++;
				if (it % 3 == 2 && n > 3) { unsigned long d = (rnd >> 8) % n; v[d] = v[n - 1]; n--; }
				if (n > 4000) break;
			}
			for (unsigned long a = 0; a < n; a++)
				for (unsigned long b = a + 1; b < n; b++) {
					unsigned long ag0 = v[a].s & ~(SIZE - 1), ag1 = (v[a].e - 1) & ~(SIZE - 1);
					unsigned long bg0 = v[b].s & ~(SIZE - 1), bg1 = (v[b].e - 1) & ~(SIZE - 1);
					if (ag0 <= bg1 && bg0 <= ag1) { if (policy) shared_new++; else shared_old++; }
				}
		}
		if (shared_new || wrong) { printf("whole-granule reservation: %lu shared granules, %lu wrong colours\n", shared_new, wrong); fail = 1; }
		if (!shared_old) { puts("model check: the len-only policy never shared a granule (test lost its power)"); fail = 1; }
		if (lkl_quartet_reserve_len(4096, 0, 4096, SIZE) != SIZE || lkl_quartet_reserve_len(4 * 4096, 0, 4096, SIZE) != SIZE ||
		    lkl_quartet_reserve_len(4 * 4096, 1, 4096, SIZE) != 2 * SIZE || lkl_quartet_reserve_len(3 * 4096, 1, 4096, SIZE) != SIZE ||
		    lkl_quartet_reserve_len(4096, 5, 4096, SIZE) != SIZE) { puts("reserve_len"); fail = 1; }
		printf("{\"granule_shared_new\":%lu,\"granule_shared_len_only\":%lu}\n", shared_new, shared_old);
	}
	if (dev_bad || file_bad) fail = 1;
	if (anon_bad == 0) { puts("model check: old policy never mismatched (test lost its power)"); fail = 1; }
	printf("{\"device_misaligned\":%lu,\"regular_misaligned\":%lu,\"old_policy_misaligned\":%lu,\"fail\":%d}\n", dev_bad, file_bad, anon_bad, fail);
	return fail;
}
'''


def check_sources():
    """The three users of the rule must all go through lkl_quartet_file_pgoff (a bare `file ? pgoff : 0` / vm_pgoff was the m3av rejection)."""
    bad = []
    for rel, must, never in (
            ('kernel/mm/mmap.c', 'lkl_quartet_file_pgoff(file, pgoff)', '(file ? pgoff : 0)'),
            ('kernel/mm/mremap.c', 'lkl_quartet_file_pgoff(vma->vm_file, vma->vm_pgoff)', '\tpgoff = vma->vm_pgoff +'),
            ('kernel/arch/lkl/mm/mmap.c', 'lkl_quartet_file_pgoff(file, pgoff)', 'file ? pgoff : 0')):
        text = (ROOT / rel).read_text()
        if must not in text or never in text:
            bad.append(rel)
    return bad


def main():
    bad = check_sources()
    if bad:
        print(json.dumps({'test': 'lkl_quartet_place_host', 'source_policy_mismatch': bad}))
        return 1
    with tempfile.TemporaryDirectory(prefix='lkl-quartet-place-') as tmp:
        src = Path(tmp) / 't.c'
        exe = Path(tmp) / 't'
        src.write_text(C)
        build = subprocess.run(['cc', '-O2', '-Wall', '-Werror', '-I', str(ROOT / 'kernel/arch/lkl/include'), str(src), '-o', str(exe)],
                               capture_output=True, text=True)
        if build.returncode:
            print(json.dumps({'test': 'lkl_quartet_place_host', 'build_stderr': build.stderr}))
            return 1
        run = subprocess.run([str(exe)], capture_output=True, text=True)
    print(json.dumps({'test': 'lkl_quartet_place_host', 'exit': run.returncode, 'stdout': run.stdout.splitlines()}))
    return run.returncode


if __name__ == '__main__':
    raise SystemExit(main())
