#!/usr/bin/env python3
"""Exercise the actual futex leaf, range, ownership and accounting code on host.

The fixture substitutes native TLS, kernel object storage and the hash's
jhash2 implementation, not the key construction or the admission predicates.
"""
from pathlib import Path
import os
import subprocess
import tempfile

from hostshm_uaccess_host import function

ROOT = Path(__file__).resolve().parents[1]
ARCH = ROOT / 'kernel/arch/lkl'
KERNEL = ROOT / 'kernel/kernel'


def main():
    handles = (ARCH / 'kernel/external_handles.inc').read_text()
    futex = (KERNEL / 'futex/futex.h').read_text()
    timer = (KERNEL / 'time/posix-cpu-timers.c').read_text()
    parts = [function(handles, sig) for sig in ('static int validate_handle(',
                                                 'static int require_bound(',
                                                 'static bool lkl_fast_task_quiet(')]
    extracts = (
        (ARCH / 'include/asm/uaccess.h', 'static __always_inline bool\nlkl_ext_user_addr_limit_ok('),
        (ARCH / 'kernel/ext_user/process.c', 'unsigned long lkl_ext_user_task_size_of('),
        (KERNEL / 'futex/core.c', 'struct futex_hash_bucket *futex_hash('),
    )
    parts += [function(path.read_text(), sig) for path, sig in extracts]
    parts += [function(timer, sig) for sig in ('static inline bool expiry_cache_is_inactive(',
                                               'bool lkl_cpu_timers_armed(', 'bool lkl_native_time_due(')]
    parts += [function(futex, sig) for sig in ('static inline void futex_private_key(',
                                               'static inline int futex_hb_waiters_pending(')]
    parts.append(function((ARCH / 'kernel/futex_fast.c').read_text(), 'bool lkl_futex_waiters_zero('))
    gate_start = handles.index('#if defined(CONFIG_FUTEX) && defined(CONFIG_MMU)')
    gate_end = handles.index('\n}', handles.index('int lkl_external_task_fast_yield(', gate_start)) + 2      # the wake, wait and yield gates share one leaf and its helpers
    parts.append(handles[gate_start:gate_end])
    with tempfile.TemporaryDirectory() as tmp:
        include = Path(tmp) / 'futex_fast_extract.h'
        include.write_text('\n\n'.join(parts))
        exe = Path(tmp) / 'test'
        for flags in ([], ['-DCONFIG_FAIL_FUTEX=1'], ['-DCONFIG_KCSAN=1'], ['-DNO_MMU'], ['-DNO_FUTEX']):
            subprocess.run([os.environ.get('CC', 'cc'), '-std=gnu11', '-O2', '-Wall', '-Werror',
                            '-Wno-unused-function', *flags, '-I', tmp,
                            ROOT / 'tests/futex_fast_kernel_host.c', '-o', exe], check=True)
            subprocess.run([exe], check=True, timeout=4)


if __name__ == '__main__':
    main()
