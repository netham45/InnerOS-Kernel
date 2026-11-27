#!/usr/bin/env python3
"""Compile the real LKL ELF core ABI and compare it with native x86-64 Linux."""
import json
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
ARCH = ROOT / 'kernel/arch/lkl/include'
CC = os.environ.get('CC', 'cc')

NATIVE = r'''
#include <stdio.h>
#include <sys/procfs.h>
int main(void) {
    printf("%zu %zu %zu\n", (size_t)ELF_NGREG,
           sizeof(elf_gregset_t), sizeof(elf_fpregset_t));
    return 0;
}
'''

KERNEL = r'''
#include <elf.h>
#include <stdio.h>
#include <string.h>
#include <asm/ptrace.h>
static struct {
    struct {
        unsigned long fs_base, gs_base;
        unsigned short fs_sel, gs_sel;
    } thread;
} task = { .thread = {0x7fffff001000UL, 0x7fffff002000UL, 0x63, 0x6b} };
#define current (&task)
#include <asm/elf.h>
#ifndef CORE_DUMP_USE_REGSET
#error "ELF dumps must use the existing full general/FP/XSAVE regset view"
#endif
int main(void) {
    struct pt_regs regs;
    elf_gregset_t image;
    unsigned long *raw = (unsigned long *)&regs;
    size_t i;
    _Static_assert(sizeof(struct pt_regs) == 21 * sizeof(unsigned long), "pt_regs ABI");
    _Static_assert(ELF_NGREG == 27, "x86-64 core register count");
    _Static_assert(sizeof(elf_gregset_t) == 216, "NT_PRSTATUS general-register ABI");
    _Static_assert(sizeof(elf_fpregset_t) == 512, "NT_PRFPREG FXSAVE ABI");
    for (i = 0; i < 21; ++i)
        raw[i] = 0x1122334400000000UL + i;
    memset(image, 0xa5, sizeof(image));
    ELF_CORE_COPY_REGS(image, &regs)
    for (i = 0; i < 21; ++i)
        if (image[i] != raw[i]) return 2;
    if (image[21] != task.thread.fs_base || image[22] != task.thread.gs_base ||
        image[23] != 0 || image[24] != 0 ||
        image[25] != task.thread.fs_sel || image[26] != task.thread.gs_sel)
        return 3;
    printf("%zu %zu %zu\n", (size_t)ELF_NGREG,
           sizeof(elf_gregset_t), sizeof(elf_fpregset_t));
    return 0;
}
'''

LIBRARY = r'''
#include <asm/elf.h>
#ifdef CORE_DUMP_USE_REGSET
#error "non-kernel or non-MMU hosts must retain their original ELF definitions"
#endif
_Static_assert(sizeof(elf_gregset_t) == sizeof(long), "library general-register type");
_Static_assert(sizeof(elf_fpregset_t) == sizeof(double), "library floating-point type");
int main(void) { return 0; }
'''


def build_and_run(directory, name, source, flags):
    path = directory / (name + '.c')
    binary = directory / name
    path.write_text(source)
    compile_result = subprocess.run([CC, '-std=gnu11', '-O2', '-Wall', '-Wextra',
                                     '-Werror', *flags, str(path), '-o', str(binary)],
                                    text=True, capture_output=True)
    if compile_result.returncode:
        raise RuntimeError(compile_result.stderr)
    return subprocess.run([str(binary)], text=True, capture_output=True, check=True)


def main():
    with tempfile.TemporaryDirectory(prefix='lkl-elf-core-') as temporary:
        directory = Path(temporary)
        native = build_and_run(directory, 'native', NATIVE, [])
        flags = ['-I' + str(ARCH), '-DCONFIG_LKL_HOST_FREEBSD_KERNEL=1',
                 '-DCONFIG_MMU=1', '-DCONFIG_64BIT=1']
        kernel = build_and_run(directory, 'kernel', KERNEL, flags)
        if kernel.stdout != native.stdout:
            raise RuntimeError(f'LKL/native ELF ABI differs: {kernel.stdout!r}/{native.stdout!r}')
        build_and_run(directory, 'library', LIBRARY,
                      ['-I' + str(ARCH), '-DCONFIG_MMU=1', '-DCONFIG_64BIT=1'])
        build_and_run(directory, 'nommu', LIBRARY,
                      ['-I' + str(ARCH), '-DCONFIG_LKL_HOST_FREEBSD_KERNEL=1', '-DCONFIG_64BIT=1'])
        mutated = directory / 'mutant/asm'
        mutated.mkdir(parents=True)
        original = (ARCH / 'asm/elf.h').read_text()
        (mutated / 'elf.h').write_text(original.replace('#define CORE_DUMP_USE_REGSET', ''))
        source = directory / 'mutant.c'
        source.write_text(KERNEL)
        mutant = subprocess.run([CC, '-std=gnu11', '-I' + str(mutated.parent),
                                 *flags, str(source), '-o', str(directory / 'mutant-bin')],
                                text=True, capture_output=True)
        if not mutant.returncode or 'ELF dumps must use' not in mutant.stderr:
            raise RuntimeError('missing CORE_DUMP_USE_REGSET mutant was not rejected')
        print(json.dumps({'test': 'lkl_elf_core_host', 'native_and_lkl': kernel.stdout.split(),
                          'general_register_values': 27, 'header_variants': ['kernel-mmu', 'library-mmu', 'kernel-nommu'],
                          'missing_regset_mutant_rejected': True, 'exit_status': 0}))
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
