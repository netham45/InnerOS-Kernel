#!/usr/bin/env python3
"""Compile the real LKL arch mmap policy against bounded host stubs (not VM proof)."""
import copy
import importlib.util
import json
import os
from pathlib import Path
import re
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
ARCH = ROOT / 'kernel/arch/lkl'


def macro(text, name):
    match = re.search(r'^#define[ \t]+' + re.escape(name) + r'[ \t]+(?:[^\n]*\\\n)*[^\n]*', text, re.M)
    if not match:
        raise AssertionError('missing architecture macro ' + name)
    return match.group(0)


STUB = r'''
#ifndef LAYOUT_HOST_STUB_H
#define LAYOUT_HOST_STUB_H
#include <assert.h>
#include <errno.h>
#include <limits.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#define READ_ONCE(x) (*(volatile __typeof__(x) *)&(x))
#define PAGE_SHIFT 12
#define PAGE_SIZE (1UL << PAGE_SHIFT)
#define PAGE_ALIGN(x) (((x) + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1))
#define SZ_128M (128UL << 20)
#define SZ_1G (1UL << 30)
#define SZ_2G (2UL << 30)
#define SZ_32M (32UL << 20)
#define VM_SHADOW_STACK 0x100000UL
typedef unsigned long vm_flags_t;
struct file { int unused; };
struct vm_unmapped_area_info {
    unsigned long flags, length, low_limit, high_limit, align_mask, align_offset, start_gap;
};
struct vm_area_struct { unsigned long start; };
#define PF_RANDOMIZE 0x400000UL
#define ADDR_COMPAT_LAYOUT 0x200000UL
#define ADDR_NO_RANDOMIZE 0x40000UL
#define MMF_TOPDOWN 29
#define CONFIG_LKL_TASK_UNMAPPED_BASE 0x100000UL
#define CONFIG_LKL_MEMORY_START 0x50000000UL
struct mm_struct { unsigned long mmap_base, flags, brk; };
struct rlimit { unsigned long rlim_cur, rlim_max; };
struct thread_struct { bool ia32_process; };
struct task_struct {
    unsigned long flags, personality;
    struct mm_struct *mm;
    struct thread_struct thread;
};
static struct task_struct task;
#define current (&task)
static bool external;
static unsigned int mmap_rnd_bits = 28;
static int sysctl_legacy_va_layout, randomize_va_space = 2;
static unsigned long stack_guard_gap = 256 * PAGE_SIZE;
static unsigned long random_value, random_calls, page_range;
static bool lkl_ext_user_active(void) { return external; }
static unsigned long get_random_long(void) { random_calls++; return random_value; }
static unsigned int get_random_u32_below(unsigned int upper)
{ random_calls++; return random_value % upper; }
static unsigned long randomize_page(unsigned long start, unsigned long range)
{ page_range = range; return start + PAGE_SIZE; }
static void clear_bit(unsigned int bit, unsigned long *value) { *value &= ~(1UL << bit); }
static void set_bit(unsigned int bit, unsigned long *value) { *value |= 1UL << bit; }
static struct vm_unmapped_area_info last_search;
static struct vm_area_struct hint_vma;
static bool hint_busy;
static struct vm_area_struct *find_vma(struct mm_struct *mm, unsigned long addr)
{ (void)mm; (void)addr; return hint_busy ? &hint_vma : NULL; }
static unsigned long vm_start_gap(struct vm_area_struct *vma) { return vma->start; }
static unsigned long vm_unmapped_area(struct vm_unmapped_area_info *info)
{ last_search = *info; return info->length > info->high_limit - info->low_limit ? (unsigned long)-ENOMEM : info->low_limit; }
static unsigned long generic_get_unmapped_area(struct file *file, unsigned long addr, unsigned long len,
    unsigned long pgoff, unsigned long flags, vm_flags_t vm_flags)
{ (void)file; (void)addr; (void)len; (void)pgoff; (void)flags; (void)vm_flags; return 0x11111000UL; }
static unsigned long generic_get_unmapped_area_topdown(struct file *file, unsigned long addr, unsigned long len,
    unsigned long pgoff, unsigned long flags, vm_flags_t vm_flags)
{ (void)file; (void)addr; (void)len; (void)pgoff; (void)flags; (void)vm_flags; return 0x22222000UL; }
#endif
'''

TEST = r'''
#include <layout_stub.h>
#include "ARCH_POLICY"
TASK_SIZE_FUNCTION
static unsigned long reference_base(unsigned long rnd, unsigned long stack)
{
    unsigned long pad = stack_guard_gap;
    if (task.flags & PF_RANDOMIZE)
        pad += (task.thread.ia32_process ? 0x7ffUL : 0x3fffffUL) << PAGE_SHIFT;
    if (stack + pad > stack) stack += pad;
    if (stack < SZ_128M) stack = SZ_128M;
    else if (stack > LKL_EXT_USER_STACK_TOP / 6 * 5) stack = LKL_EXT_USER_STACK_TOP / 6 * 5;
    return PAGE_ALIGN(LKL_EXT_USER_STACK_TOP - stack - rnd);
}
int main(void)
{
    struct mm_struct mm = { .brk = 0x555560000000UL };
    struct rlimit rlim = { 8UL << 20, ULONG_MAX };
    unsigned int checks = 0;
#define CHECK(x) do { checks++; assert(x); } while (0)
    external = false;
    task.flags = PF_RANDOMIZE;
    task.personality = ADDR_COMPAT_LAYOUT;
    sysctl_legacy_va_layout = 1;
    mm.flags = (1UL << MMF_TOPDOWN) | 7;
    arch_pick_mmap_layout(&mm, &rlim);
    CHECK(mm.mmap_base == CONFIG_LKL_TASK_UNMAPPED_BASE);
    CHECK(mm.flags == 7);
    CHECK(random_calls == 0);
    CHECK(arch_mmap_rnd() == 0);
    CHECK(arch_align_stack(0x12345UL) == 0x12345UL);
    CHECK(arch_randomize_brk(&mm) == mm.brk);
    CHECK(STACK_RND_MASK == 0x7ffUL);
    CHECK(ELF_ET_DYN_BASE == (CONFIG_LKL_MEMORY_START - 16 * PAGE_SIZE) / 3 * 2);
    CHECK(TASK_SIZE == ~0UL);
    external = true;
    task.flags = 0;
    task.personality = 0;
    sysctl_legacy_va_layout = 0;
    arch_pick_mmap_layout(&mm, &rlim);
    CHECK(mm.flags == ((1UL << MMF_TOPDOWN) | 7));
    CHECK(mm.mmap_base == PAGE_ALIGN(LKL_EXT_USER_STACK_TOP - SZ_128M));
    CHECK(random_calls == 0);
    CHECK(STACK_RND_MASK == 0x3fffffUL);
    CHECK(ELF_ET_DYN_BASE == LKL_EXT_USER_TASK_SIZE / 3 * 2);
    CHECK(TASK_SIZE == LKL_EXT_USER_TASK_SIZE);
    const unsigned long stacks[] = {0, 8UL << 20, 512UL << 20,
        LKL_EXT_USER_STACK_TOP / 2, ULONG_MAX - PAGE_SIZE, ULONG_MAX};
    for (unsigned int bits = 28; bits <= 32; bits++) {
        mmap_rnd_bits = bits;
        for (unsigned int randomized = 0; randomized < 2; randomized++) {
            task.flags = randomized ? PF_RANDOMIZE : 0;
            random_value = ULONG_MAX;
            unsigned long rnd = randomized ? ((1UL << bits) - 1) << PAGE_SHIFT : 0;
            CHECK(arch_mmap_rnd() == rnd);
            for (unsigned int i = 0; i < sizeof(stacks) / sizeof(stacks[0]); i++) {
                rlim.rlim_cur = stacks[i];
                task.personality = 0;
                sysctl_legacy_va_layout = 0;
                arch_pick_mmap_layout(&mm, &rlim);
                CHECK(mm.flags & (1UL << MMF_TOPDOWN));
                CHECK(mm.mmap_base == reference_base(rnd, stacks[i]));
                CHECK(mm.mmap_base < LKL_EXT_USER_STACK_TOP);
                CHECK(mm.mmap_base > (1UL << 32));
                task.personality = ADDR_COMPAT_LAYOUT;
                arch_pick_mmap_layout(&mm, &rlim);
                CHECK(!(mm.flags & (1UL << MMF_TOPDOWN)));
                CHECK(mm.mmap_base == PAGE_ALIGN(LKL_EXT_USER_TASK_SIZE / 3) + rnd);
                task.personality = 0;
                sysctl_legacy_va_layout = 1;
                arch_pick_mmap_layout(&mm, &rlim);
                CHECK(!(mm.flags & (1UL << MMF_TOPDOWN)));
                CHECK(mm.mmap_base == PAGE_ALIGN(LKL_EXT_USER_TASK_SIZE / 3) + rnd);
            }
        }
    }
    task.personality = ADDR_NO_RANDOMIZE;
    random_value = 8191;
    CHECK(arch_align_stack(0x12345UL) == 0x12340UL);
    task.personality = 0;
    randomize_va_space = 0;
    CHECK(arch_align_stack(0x12345UL) == 0x12340UL);
    randomize_va_space = 2;
    CHECK(arch_align_stack(0x12345UL) == ((0x12345UL - 8191) & ~0xfUL));
    CHECK(arch_randomize_brk(&mm) == mm.brk + PAGE_SIZE);
    CHECK(page_range == SZ_1G);
    task.mm = &mm;
    task.flags = 0;
    CHECK(MAP_32BIT == 0x40);
    CHECK(arch_get_unmapped_area(NULL, 0, PAGE_SIZE, 0, MAP_32BIT, 0) == SZ_1G);
    CHECK(last_search.high_limit == SZ_2G);
    CHECK(arch_get_unmapped_area_topdown(NULL, 0, PAGE_SIZE, 0, MAP_32BIT, 0) == SZ_1G);
    CHECK(arch_get_unmapped_area_topdown(NULL, 0x20000, PAGE_SIZE, 0, MAP_32BIT, 0) == 0x20000);
    CHECK(arch_get_unmapped_area_topdown(NULL, LKL_EXT_USER_STACK_TOP / 2, PAGE_SIZE, 0, MAP_32BIT, 0) == SZ_1G);
    CHECK(arch_get_unmapped_area_topdown(NULL, 0, SZ_2G + PAGE_SIZE, 0, MAP_32BIT, 0) == (unsigned long)-ENOMEM);
    CHECK(arch_get_unmapped_area_topdown(NULL, 0, SZ_1G + PAGE_SIZE, 0, MAP_32BIT, 0) == (unsigned long)-ENOMEM);
    task.flags = PF_RANDOMIZE;
    CHECK(arch_get_unmapped_area_topdown(NULL, 0, PAGE_SIZE, 17, MAP_32BIT, VM_SHADOW_STACK) == SZ_1G + PAGE_SIZE);
    CHECK(page_range == SZ_32M);
    CHECK(last_search.align_offset == 17 * PAGE_SIZE);
    CHECK(last_search.start_gap == PAGE_SIZE);
    hint_busy = true;
    hint_vma.start = 0x21000;
    CHECK(arch_get_unmapped_area_topdown(NULL, 0x20000, 2 * PAGE_SIZE, 0, MAP_32BIT, 0) == SZ_1G + PAGE_SIZE);
    hint_busy = false;
    CHECK(arch_get_unmapped_area(NULL, 0, PAGE_SIZE, 0, 0, 0) == 0x11111000UL);
    CHECK(arch_get_unmapped_area_topdown(NULL, 0, PAGE_SIZE, 0, 0, 0) == 0x22222000UL);
    CHECK(arch_get_unmapped_area_topdown(NULL, 0x555550000000UL, PAGE_SIZE, 0, MAP_32BIT | MAP_FIXED, 0) == 0x22222000UL);
    external = false;
    CHECK(arch_get_unmapped_area(NULL, 0, PAGE_SIZE, 0, MAP_32BIT, 0) == 0x11111000UL);
    CHECK(arch_get_unmapped_area_topdown(NULL, 0, PAGE_SIZE, 0, MAP_32BIT, 0) == 0x22222000UL);
    unsigned int ia32_start = checks;
    external = true;
    task.thread.ia32_process = true;
    task.personality = 0;
    sysctl_legacy_va_layout = 0;
    CHECK(TASK_SIZE == 0xffffe000UL);
    CHECK(LKL_EXT_USER_STACK_TOP == 0xffffe000UL - 16 * PAGE_SIZE);
    CHECK(STACK_RND_MASK == 0x7ffUL);
    const unsigned long compat_stacks[] = {0, 8UL << 20, 512UL << 20,
        0xffffe000UL / 2, ULONG_MAX - PAGE_SIZE, ULONG_MAX};
    for (unsigned int bits = 28; bits <= 32; bits++) {
        mmap_rnd_bits = bits;
        for (unsigned int randomized = 0; randomized < 2; randomized++) {
            task.flags = randomized ? PF_RANDOMIZE : 0;
            random_value = ULONG_MAX;
            unsigned long rnd = randomized ? 0xffUL << PAGE_SHIFT : 0;
            CHECK(arch_mmap_rnd() == rnd);
            for (unsigned int i = 0; i < sizeof(compat_stacks) / sizeof(compat_stacks[0]); i++) {
                rlim.rlim_cur = compat_stacks[i];
                task.personality = 0;
                sysctl_legacy_va_layout = 0;
                arch_pick_mmap_layout(&mm, &rlim);
                CHECK(mm.flags & (1UL << MMF_TOPDOWN));
                CHECK(mm.mmap_base == reference_base(rnd, compat_stacks[i]));
                CHECK(mm.mmap_base < 0xffffe000UL - 16 * PAGE_SIZE);
                CHECK(mm.mmap_base < (1UL << 32));
                task.personality = ADDR_COMPAT_LAYOUT;
                arch_pick_mmap_layout(&mm, &rlim);
                CHECK(!(mm.flags & (1UL << MMF_TOPDOWN)));
                CHECK(mm.mmap_base == PAGE_ALIGN(0xffffe000UL / 3) + rnd);
                task.personality = 0;
                sysctl_legacy_va_layout = 1;
                arch_pick_mmap_layout(&mm, &rlim);
                CHECK(!(mm.flags & (1UL << MMF_TOPDOWN)));
                CHECK(mm.mmap_base == PAGE_ALIGN(0xffffe000UL / 3) + rnd);
            }
        }
    }
    CHECK(arch_get_unmapped_area(NULL, 0, PAGE_SIZE, 0, MAP_32BIT, 0) == 0x11111000UL);
    CHECK(arch_get_unmapped_area_topdown(NULL, 0, PAGE_SIZE, 0, MAP_32BIT, 0) == 0x22222000UL);
    mm.brk = 0x40000000UL;
    CHECK(arch_randomize_brk(&mm) == mm.brk + PAGE_SIZE);
    CHECK(page_range == SZ_32M);
    external = false;
    CHECK(TASK_SIZE == ~0UL);
    CHECK(arch_mmap_rnd() == 0);
    arch_pick_mmap_layout(&mm, &rlim);
    CHECK(mm.mmap_base == CONFIG_LKL_TASK_UNMAPPED_BASE);
    CHECK(arch_randomize_brk(&mm) == mm.brk);
    task.thread.ia32_process = false;
    printf("{\"test\":\"lkl_mmap_layout_host\",\"checks\":%u,\"ia32_checks\":%u,\"failures\":0}\n",
           checks, checks - ia32_start);
    return 0;
}
'''


def main():
    config = (ARCH / 'Kconfig').read_text()
    host = config.split('config LKL_HOST_FREEBSD_KERNEL\n', 1)[1].split('\nconfig ', 1)[0]
    assert 'select ARCH_HAS_ELF_RANDOMIZE if MMU' in host
    assert 'select HAVE_ARCH_MMAP_RND_BITS if MMU' in host
    assert 'ARCH_WANT_DEFAULT_TOPDOWN_MMAP_LAYOUT' not in host
    for name, value in [('MIN', 28), ('MAX', 32)]:
        assert re.search(r'config ARCH_MMAP_RND_BITS_' + name + r'\n\s+default ' + str(value) + r' if LKL_HOST_FREEBSD_KERNEL', config)
    processor = (ARCH / 'include/asm/processor.h').read_text()
    assert '#ifdef CONFIG_LKL_HOST_FREEBSD_KERNEL\n#define HAVE_ARCH_PICK_MMAP_LAYOUT 1' in processor
    limit = macro((ARCH / 'include/asm/ext_user.h').read_text(), 'LKL_EXT_USER_TASK_SIZE')
    process = (ARCH / 'kernel/ext_user/process.c').read_text()
    task_size_functions = []
    for name in ('lkl_ext_user_task_size_of', 'lkl_ext_user_task_size'):
        definition = re.search(r'^unsigned long ' + name + r'\([^()\n]*\)\n\{.*?^\}',
                               process, re.M | re.S)
        if definition is None:
            raise AssertionError('missing production ' + name + ' definition')
        task_size_functions.append(definition.group(0))
    with tempfile.TemporaryDirectory(prefix='lkl-mmap-layout-') as tmp:
        root = Path(tmp)
        (root / 'linux').mkdir()
        (root / 'asm').mkdir()
        (root / 'linux/sched').mkdir()
        (root / 'linux/sched/mm.h').write_text('#include <layout_stub.h>\n')
        (root / 'uapi/asm').mkdir(parents=True)
        (root / 'uapi/asm/mman.h').write_text('#define MAP_FIXED 0x10\n')
        (root / 'asm/mman.h').symlink_to(ARCH / 'include/asm/mman.h')
        (root / 'linux/mman.h').write_text('#include <layout_stub.h>\n#include <asm/mman.h>\n')
        (root / 'layout_stub.h').write_text(STUB)
        for name in ['elf-randomize', 'mm', 'personality', 'random', 'sched', 'security', 'sizes']:
            (root / 'linux' / (name + '.h')).write_text('#include <layout_stub.h>\n')
        processor_stub = '\n'.join([limit, 'unsigned long lkl_ext_user_task_size(void);',
                                    macro(processor, 'TASK_SIZE'),
                                    macro(processor, 'LKL_EXT_USER_STACK_TOP'),
                                    macro(processor, 'STACK_TOP')]) + '\n'
        (root / 'asm/processor.h').write_text(processor_stub)
        for name in ['elf.h', 'exec.h', 'user.h']:
            (root / 'asm' / name).symlink_to(ARCH / 'include/asm' / name)
        source = root / 'test.c'
        source.write_text(TEST.replace('ARCH_POLICY', str(ARCH / 'mm/mmap.c'))
                          .replace('TASK_SIZE_FUNCTION', '\n\n'.join(task_size_functions)))
        binary = root / 'test'
        compile_command = [os.environ.get('CC', 'gcc'), '-std=gnu11', '-O2', '-Wall', '-Wextra', '-Werror',
                           '-DCONFIG_LKL_HOST_FREEBSD_KERNEL=1', '-DCONFIG_MMU=1', '-DCONFIG_64BIT=1',
                           '-I' + str(root), str(source), '-o', str(binary)]
        subprocess.run(compile_command, check=True)
        result = subprocess.run([str(binary)], check=True, text=True, capture_output=True)
        summary = json.loads(result.stdout)
        summary['ia32_mutants'] = []
        mutants = [
            ('compat-task-size-is-x64', 'processor.h',
             '#undef TASK_SIZE\n#define TASK_SIZE (lkl_ext_user_active() ? LKL_EXT_USER_TASK_SIZE : ~0UL)\n'),
            ('compat-stack-mask-is-x64', 'elf.h',
             '#undef STACK_RND_MASK\n#define STACK_RND_MASK (lkl_ext_user_active() ? 0x3fffffUL : 0x7ffUL)\n'),
        ]
        for label, header, override in mutants:
            target = root / 'asm' / header
            if header == 'processor.h':
                target.write_text(processor_stub + override)
            else:
                target.unlink()
                target.write_text('#include "' + str(ARCH / 'include/asm/elf.h') + '"\n' + override)
            subprocess.run(compile_command, check=True)
            mutant = subprocess.run([str(binary)], cwd=root, capture_output=True)
            assert mutant.returncode == -6, 'compat mutant did not hit a runtime assertion: ' + label
            summary['ia32_mutants'].append(label)
            if header == 'processor.h':
                target.write_text(processor_stub)
            else:
                target.unlink()
                target.symlink_to(ARCH / 'include/asm/elf.h')
        (root / 'asm-generic').mkdir()
        (root / 'asm-generic/exec.h').write_text('#define arch_align_stack(x) (x)\n')
        source.write_text('#include <assert.h>\n#define STACK_TOP 0x50000000UL\n'
                          '#include <asm/elf.h>\n#include <asm/exec.h>\n'
                          'int main(void) { assert(arch_align_stack(0x12345UL) == 0x12345UL);\n'
                          '#ifdef CONFIG_MMU\nassert(ELF_ET_DYN_BASE == STACK_TOP / 3 * 2);\n#endif\nreturn 0; }\n')
        summary['header_variants'] = []
        for label, defines in [('library-mmu', ['-DCONFIG_MMU=1']), ('host-nommu', ['-DCONFIG_LKL_HOST_FREEBSD_KERNEL=1'])]:
            subprocess.run([os.environ.get('CC', 'gcc'), '-std=gnu11', '-O2', '-Wall', '-Wextra', '-Werror',
                            *defines, '-I' + str(root), str(source), '-o', str(binary)], check=True)
            subprocess.run([str(binary)], check=True)
            summary['header_variants'].append(label)
    spec = importlib.util.spec_from_file_location('mmap_layout_compare', ROOT / 'tests/mmap_layout_compare.py')
    compare = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(compare)
    record = {'failures': 0, 'image': 0x555555555000, 'anonymous_first': 0x7f0000001000,
              'anonymous_second': 0x7f0000000000, 'stack': 0x7fffffff0000, 'vdso': 0x7f1000000000,
              'brk': 0x555560001000, 'has_interp': 0, 'elf_type': 3, 'classes': {'allocation': 'topdown'},
              'map32': 0x40000000, 'highhint32': 0x40001000, 'lowhint32': 0x20000,
              'fixed32': 0x7f0000001000, 'oversized32_errno': 12,
              'maps': ['555555555000-555555556000 r-xp 00000000 00:00 1 /fixture',
                       '40000000-40002000 rw-p 00000000 00:00 0',
                       '20000-21000 rw-p 00000000 00:00 0',
                       '7f0000000000-7f0000002000 rw-p 00000000 00:00 0',
                       '7f0ffffff000-7f1000000000 r--p 00000000 00:00 0 [vvar]',
                       '7ffffffef000-7fffffff1000 rw-p 00000000 00:00 0 [stack]',
                       '7f1000000000-7f1000001000 r-xp 00000000 00:00 0 [vdso]',
                       '555560000000-555560001000 rw-p 00000000 00:00 0 [heap]']}
    good = {'cases': {'fixture/default': {'exit_status': 0, 'timed_out': False, 'record': record}}}
    assert not compare.compare(good, good)
    for field, value in [('image', 0x100000), ('maps', []), ('classes', {'allocation': 'legacy'}), ('failures', 1), ('map32', 0x7f0000000000)]:
        bad = copy.deepcopy(good)
        bad['cases']['fixture/default']['record'][field] = value
        assert compare.compare(good, bad), 'comparison gate accepted mutant ' + field
    assert compare.compare(good, {'cases': {}})
    summary['comparison_mutants'] = 6
    print(json.dumps(summary))
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
