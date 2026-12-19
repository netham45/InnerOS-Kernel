#!/usr/bin/env python3
"""Exercise the real lkl_kernel_vma_at() of kernel/arch/lkl/kernel/ext_user/mm_fault.inc on the host: with no VMA held it is the maple-tree lookup, with the per-VMA-locked VMA held
(current->thread.fault_vma) it answers that VMA for addresses inside it and NO VMA (never a tree walk, which is unsafe without mmap_lock) for everything else; the call sites exist."""
from pathlib import Path
import os
import subprocess
import tempfile

from hostshm_uaccess_host import function

ROOT = Path(__file__).resolve().parents[1]
INC = ROOT / 'kernel/arch/lkl/kernel/ext_user/mm_fault.inc'


def main():
    fault = INC.read_text()
    body = function(fault, 'static inline struct vm_area_struct *lkl_kernel_vma_at(')
    # every helper that looked the VMA up by address under mmap_lock goes through it; only the fault handler itself and the uaccess paths still walk the tree
    assert fault.count('lkl_kernel_vma_at(mm, address)') == 5, fault.count('lkl_kernel_vma_at(mm, address)')
    assert fault.count('vma_lookup(mm, address)') == 2 and fault.count('vma_lookup(current->mm, address)') == 1
    assert 'WRITE_ONCE(current->thread.fault_vma, vma);' in fault and 'WRITE_ONCE(current->thread.fault_vma, NULL);' in fault
    with tempfile.TemporaryDirectory() as tmp:
        (Path(tmp) / 'vma_at_extract.h').write_text(body)
        exe = Path(tmp) / 'test'
        subprocess.run([os.environ.get('CC', 'cc'), '-std=gnu11', '-O2', '-Wall', '-Werror', '-I', tmp, ROOT / 'tests/vma_at_host.c', '-o', exe], check=True)
        subprocess.run([exe], check=True, timeout=4)
        print('vma_at: PASS')


if __name__ == '__main__':
    main()
