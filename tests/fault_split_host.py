#!/usr/bin/env python3
"""Exercise the real fault-split counters of kernel/arch/lkl/kernel/ext_user/mm_fault.inc on the host: the LKL_FSP_NOTE macro (fast / slow split at
LKL_FSPLIT_SLOW_CYCLES, per-group indices) and lkl_ext_user_fault_split_snapshot (per-CPU sum, truncation, argument check), SMP and UP, split on and off.
The fixture substitutes only the per-CPU slot lookup and the profile storage type; the macro and the snapshot text are extracted from the source."""
from pathlib import Path
import os
import re
import subprocess
import tempfile

from hostshm_uaccess_host import function

ROOT = Path(__file__).resolve().parents[1]
ARCH = ROOT / 'kernel/arch/lkl'


def main():
    fault = (ARCH / 'kernel/ext_user/mm_fault.inc').read_text()
    header = (ARCH / 'include/asm/ext_user.h').read_text()
    begin = fault.index('/* Fast / slow split of where a fault')
    end = fault.index('static struct lkl_ext_user_native_ready_profile lkl_kernel_native_ready_profile;')
    defines = '\n'.join(re.findall(r'^#define LKL_FSPLIT_\w+ .*$', header, re.M))
    assert 'LKL_FSPLIT_SLOW_CYCLES' in defines and 'LKL_FSPLIT_N 23' in defines and 'LKL_FSPLIT_VMA 20' in defines
    parts = [fault[begin:end], function(fault, 'int lkl_ext_user_fault_split_snapshot(')]
    for must in ('LKL_FSP_NOTE(LKL_FSPLIT_MMAP', 'LKL_FSP_NOTE(LKL_FSPLIT_FAULT',
                 'LKL_FSPLIT_MAJOR : (fault & VM_FAULT_RETRY) ? LKL_FSPLIT_RETRY : LKL_FSPLIT_MINOR'):
        assert must in fault, must                     # the three call sites exist
    with tempfile.TemporaryDirectory() as tmp:
        (Path(tmp) / 'fault_split_defs.h').write_text(defines)
        (Path(tmp) / 'fault_split_extract.h').write_text('\n\n'.join(parts))
        exe = Path(tmp) / 'test'
        for flags in (['-DSMP=1', '-DSPLIT=1'], ['-DSMP=0', '-DSPLIT=1'], ['-DSMP=1', '-DSPLIT=0'], ['-DSMP=0', '-DSPLIT=0']):
            subprocess.run([os.environ.get('CC', 'cc'), '-std=gnu11', '-O2', '-Wall', '-Werror', '-Wno-unused-function', *flags, '-I', tmp,
                            ROOT / 'tests/fault_split_host.c', '-o', exe], check=True)
            subprocess.run([exe], check=True, timeout=4)
        print('fault split counters: all variants PASS')


if __name__ == '__main__':
    main()
