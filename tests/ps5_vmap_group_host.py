#!/usr/bin/env python3
"""Host test of the host-granule vmap() planning shipped in kernel/mm/lkl_vmap_group.h (used by kernel/mm/vmalloc.c vmap(): container-aligned area, whole containers, last container
completed from the physical neighbours of its first page).  The header is compiled and run as is; the fbdev-shmem dumb buffer (1920x1080x4 = 2025 pages, 16 KiB container = 4 pages)
is the case that failed silently (-EINVAL => NULL => ret=-12) before the fix."""
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
C = r'''
#include <stdio.h>
#include "lkl_vmap_group.h"
int main(void)
{
	unsigned int fail = 0, count, group;
	/* totals */
	struct { unsigned c, g, t; } t[] = { {2025, 4, 2028}, {2048, 4, 2048}, {1, 4, 4}, {3, 4, 4}, {4, 4, 4}, {5, 4, 8}, {7, 1, 7}, {2025, 1, 2025}, {512, 4, 512} };
	for (unsigned i = 0; i < sizeof(t) / sizeof(*t); i++)
		if (lkl_vmap_total(t[i].c, t[i].g) != t[i].t) { printf("total(%u,%u)=%u want %u\n", t[i].c, t[i].g, lkl_vmap_total(t[i].c, t[i].g), t[i].t); fail++; }
	/* every count 1..4099 for container sizes 1, 2, 4, 8: whole containers, minimal, and the padding continues the last container's physical run */
	for (group = 1; group <= 8; group <<= 1)
		for (count = 1; count <= 4099; count++) {
			unsigned total = lkl_vmap_total(count, group), i;
			unsigned long head = 0x1000 * group + 0x40;	/* a container-aligned head pfn of the last container */
			if (total % group || total < count || total - count >= group) { printf("bad total %u for %u/%u\n", total, count, group); fail++; continue; }
			for (i = count; i < total; i++) {
				unsigned long p = lkl_vmap_pad_pfn(head, total, group, i);
				if (p != head + (i - (total - group)) || p < head || p >= head + group) { printf("bad pad %u/%u i=%u pfn=%lx\n", count, group, i, p); fail++; }
			}
		}
	/* the fbdev case: 2025 pages / 4 per container: one container padded by 3 */
	if (lkl_vmap_total(2025, 4) - 2025 != 3 || lkl_vmap_pad_pfn(0x4000, 2028, 4, 2025) != 0x4001 || lkl_vmap_pad_pfn(0x4000, 2028, 4, 2027) != 0x4003) { printf("fbdev case\n"); fail++; }
	/* Direct-map fallback only for a single page or a physically contiguous
	 * run that begins partway through a host-granule quartet. */
	if (!lkl_vmap_direct_candidate(0x4001, 1, 4) ||
	    !lkl_vmap_direct_candidate(0x4000, 1, 4) ||
	    !lkl_vmap_direct_candidate(0x4002, 3, 4) ||
	    lkl_vmap_direct_candidate(0x4000, 4, 4) ||
	    lkl_vmap_direct_candidate(0x4000, 2025, 4))
		{ printf("direct-map candidate\n"); fail++; }
	printf("ps5_vmap_group_host: %u failures\n", fail);
	return fail != 0;
}
'''


class VmapGroup(unittest.TestCase):
    def test_header_plan(self):
        with tempfile.TemporaryDirectory(dir=ROOT / 'build') as tmp:
            src, exe = Path(tmp) / 't.c', Path(tmp) / 't'
            src.write_text(C)
            subprocess.run(['gcc', '-O1', '-Wall', '-Werror', '-I', str(ROOT / 'kernel/mm'), '-o', str(exe), str(src)], check=True)
            done = subprocess.run([str(exe)], capture_output=True, text=True)
            self.assertEqual(done.returncode, 0, done.stdout)
            self.assertIn('0 failures', done.stdout)

    def test_vmalloc_uses_the_shared_plan(self):
        text = (ROOT / 'kernel/mm/vmalloc.c').read_text()
        self.assertIn('#include "lkl_vmap_group.h"', text)
        self.assertIn('lkl_vmap_total(count, group)', text)
        self.assertIn('lkl_vmap_pad_pfn(', text)
        self.assertIn('__get_vm_area_node(size, host_size, PAGE_SHIFT', text)
        self.assertIn('lkl_vmap_direct_candidate(', text)
        self.assertIn('return vmap(pages, count, VM_MAP, PAGE_KERNEL);', text)


if __name__ == '__main__':
    unittest.main()
