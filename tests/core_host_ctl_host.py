#!/usr/bin/env python3
"""Host test of the host view ops (core/entry/host_ctl.c): every LKL_CTL_HOST_* op against a mocked process table, memory and physical memory, both call
flavours, the guest's host_ctl door and the phys projection hook; plus the ABI mirror of kernel/arch/lkl/include/asm/host_view.h.  Modes: plain, --smp, --tsan."""
import argparse, os, subprocess, sys, tempfile
from pathlib import Path

ROOT = Path(os.environ.get('CORE_HOSTCTL_ROOT') or Path(__file__).resolve().parents[1])

MIRROR = r'''
#include <stddef.h>
#include <stdio.h>
typedef unsigned int __u32; typedef unsigned long long __u64;
#define lkl_u32 __u32
#define lkl_u64 __u64
#include "lkl_core_abi.h"
#undef lkl_u32
#undef lkl_u64
'''

def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument('--smp', action='store_true'); ap.add_argument('--tsan', action='store_true')
    args = ap.parse_args()
    cc = os.environ.get('CORE_CC', 'gcc')
    with tempfile.TemporaryDirectory(prefix='core-hostctl-') as tmp:
        exe = str(Path(tmp) / 'core_host_ctl_host')
        cmd = [cc, '-O1', '-g', '-std=gnu11', '-fno-builtin', '-DLKL_CORE_TEST=1', *(['-DLKL_SMP=1'] if args.smp else []),
               *(['-fsanitize=thread'] if args.tsan else []), '-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter', '-Wno-missing-field-initializers',
               '-I', str(ROOT / 'core/include'), '-I', str(ROOT / 'core/entry'), '-I', str(ROOT / 'core/host'), '-I', str(ROOT / 'kernel/arch/lkl/include'),
               str(ROOT / 'core/entry/host_ctl.c'), str(ROOT / 'tests/core_host_ctl_host.c'), '-o', exe]
        b = subprocess.run(cmd, capture_output=True, text=True)
        if b.returncode:
            print(b.stdout + b.stderr); return 1
        r = subprocess.run([exe], capture_output=True, text=True, timeout=120)
        print(r.stdout + r.stderr, end='')
        if r.returncode:
            return r.returncode
        # ABI mirror: the guest kernel's structures must have the core's exact sizes and offsets
        src = ROOT / 'kernel/arch/lkl/include/asm/host_view.h'
        core = (ROOT / 'core/include/lkl_core_abi.h').read_text()
        names = ['lkl_host_pool', 'lkl_host_mem_info', 'lkl_host_proc_memt', 'lkl_host_proc_extra', 'lkl_host_proc_info', 'lkl_host_map_entry',
                 'lkl_ctl_host_mem_args', 'lkl_ctl_host_phys_info_args', 'lkl_ctl_host_phys_args', 'lkl_ctl_host_phys_map_args', 'lkl_ctl_host_proc_list_args',
                 'lkl_ctl_host_proc_info_args', 'lkl_ctl_host_proc_maps_args', 'lkl_ctl_host_active_args']
        def prog(header_incl):
            lines = ['#include <stddef.h>', '#include <stdio.h>', 'typedef unsigned int __u32; typedef unsigned long long __u64;', header_incl, 'int main(void){']
            lines += [f'printf("{n} %zu\\n", sizeof(struct {n}));' for n in names]
            lines += ['printf("maps %zu %zu %zu\\n", offsetof(struct lkl_ctl_host_proc_maps_args, skip), offsetof(struct lkl_ctl_host_proc_maps_args, gen), offsetof(struct lkl_ctl_host_proc_info_args, info));',
                      'printf("ops %d %d %d %d\\n", LKL_CTL_HOST_MEM, LKL_CTL_HOST_PHYS_MAPPABLE, LKL_CTL_HOST_PROC_MAPS, LKL_CTL_HOST_ACTIVE_SET); return 0; }']
            return '\n'.join(lines)
        outs = []
        for inc, flags in (('#include "lkl_core_abi.h"', ['-I', str(ROOT / 'core/include')]),
                           ('#include "' + str(src) + '"', [])):
            c = Path(tmp) / 'mirror.c'
            c.write_text(prog(inc).replace('#include "lkl_core_abi.h"', '#include "lkl_core_abi.h"'))
            e = str(Path(tmp) / 'mirror')
            extra = ['-I', str(ROOT / 'core/include')] if flags else ['-I', str(Path(tmp) / 'fakelinux')]
            if not flags:
                d = Path(tmp) / 'fakelinux' / 'linux'; d.mkdir(parents=True, exist_ok=True)
                (d / 'types.h').write_text('')           # the mirror includes <linux/types.h>; __u32/__u64 are typedef'd by the probe
            m = subprocess.run([cc, '-std=gnu11', '-Wall', *extra, str(c), '-o', e], capture_output=True, text=True)
            if m.returncode:
                print(m.stderr); return 1
            outs.append(subprocess.run([e], capture_output=True, text=True).stdout)
        if outs[0] != outs[1]:
            print('ABI MIRROR MISMATCH\ncore:\n' + outs[0] + 'kernel:\n' + outs[1]); return 1
        print('abi mirror: %d structures equal' % len(names))
    return 0

sys.exit(main())
