#!/usr/bin/env python3
"""What a GPU buffer may take (virtgpu_gtt_idle.c), whose pages go for it and how they come back, in a real kernel: a User-Mode Linux build of the pinned tree with the
driver's own file and this repo's reclaim, swap and page-fault code (mm/), programs that use their memory and programs that do not, swap, and a kernel that grows after
the game has taken all it could (tests/virtgpu_idle_uml/).

Usage: tests/virtgpu_idle_uml_host.py --source LINUX_TREE --work DIR [--jobs N] [--only BOOT] [--kernel DIR]
  LINUX_TREE  an extracted copy of the pinned upstream commit (kernel/.upstream), e.g. `git -C vendor/lkl archive <pin> | tar x -C DIR`; files are added to it.
  --kernel    another version of this repo's kernel/ directory, to compare with
Two boots: `all` parts but the last, and `files`, a game that comes back to its files.
Exit status 0 = every check passed.  About seven minutes after the build, 1 GiB of memory, no VM.
"""
import argparse, os, re, subprocess, sys
from pathlib import Path

import swap_reclaim_uml_host

ROOT = Path(__file__).resolve().parents[1]
DRIVER = ('virtgpu_gtt_idle.c', 'virtgpu_gtt_idle.h', 'virtgpu_gtt_policy.h')
ZRAM = ['drivers/block/zram/' + n for n in ('Kconfig', 'zram_drv.c', 'zram_drv.h')]
BOOTS = ('all', 'files')
CONFIG = ['CONFIG_64BIT=y', 'CONFIG_PRINTK=y', 'CONFIG_TTY=y', 'CONFIG_STDERR_CONSOLE=y', 'CONFIG_NULL_CHAN=y', 'CONFIG_BINFMT_ELF=y', 'CONFIG_PROC_FS=y', 'CONFIG_SYSFS=y',
          'CONFIG_BLK_DEV_INITRD=y', 'CONFIG_FUTEX=y', 'CONFIG_POSIX_TIMERS=y', 'CONFIG_HIGH_RES_TIMERS=y', 'CONFIG_MULTIUSER=y', 'CONFIG_DEVTMPFS=y', 'CONFIG_SHMEM=y',
          'CONFIG_TMPFS=y', 'CONFIG_BLOCK=y', 'CONFIG_BLK_DEV=y', 'CONFIG_BLK_DEV_UBD=y', 'CONFIG_BLK_WBT=y', 'CONFIG_BLK_WBT_MQ=y', 'CONFIG_SWAP=y', 'CONFIG_COMPACTION=y', 'CONFIG_MIGRATION=y',
          'CONFIG_CGROUPS=y', 'CONFIG_MEMCG=y', 'CONFIG_SYSCTL=y', 'CONFIG_PROC_SYSCTL=y', 'CONFIG_VIRTIO_UML=y', 'CONFIG_VIRTIO_BLK=y', 'CONFIG_ADVISE_SYSCALLS=y',
          'CONFIG_VM_EVENT_COUNTERS=y', 'CONFIG_IDLE_PAGE_TRACKING=y', 'CONFIG_PAGE_IDLE_FLAG=y', 'CONFIG_DEBUG_KERNEL=y', 'CONFIG_DEBUG_ATOMIC_SLEEP=y', 'CONFIG_KERNEL_STACK_ORDER=4',
          'CONFIG_ZRAM=y', 'CONFIG_ZRAM_BACKEND_ZSTD=y', 'CONFIG_ZRAM_DEF_COMP_ZSTD=y', 'CONFIG_ZRAM_WRITEBACK=y', 'CONFIG_ZRAM_WRITEBACK_SWAP=y']


def put(path, text):
    if not path.exists() or path.read_text() != text:
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(text)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--source', type=Path, required=True)
    ap.add_argument('--work', type=Path, required=True)
    ap.add_argument('--jobs', type=int, default=2)
    ap.add_argument('--only', choices=BOOTS, help='one boot of them')
    ap.add_argument('--kernel', type=Path, default=ROOT / 'kernel')
    a = ap.parse_args()
    src, work = a.source.resolve(), a.work.resolve()
    out = work / 'kernel'
    out.mkdir(parents=True, exist_ok=True)

    for name in DRIVER:
        put(src / 'mm/virtgpu_idle_test' / name, (a.kernel / 'drivers/gpu/drm/virtio' / name).read_text())
    put(src / 'mm/virtgpu_idle_test/test.c', (ROOT / 'tests/virtgpu_idle_uml/test.c').read_text())
    for name in swap_reclaim_uml_host.FILES + ZRAM:
        put(src / name, (a.kernel / name).read_text())
    for name in ('cpu_acct.h', 'ext_user_mm.h'):
        put(src / 'arch/um/include/asm' / name, (ROOT / 'tests/swap_reclaim_uml/asm' / name).read_text())
    put(src / 'arch/um/include/asm/virtgpu_export.h', (a.kernel / 'arch/lkl/include/asm/virtgpu_export.h').read_text())
    put(src / 'mm/virtgpu_idle_test/Makefile', 'ccflags-y := -I$(src)\nobj-y := virtgpu_gtt_idle.o test.o\n')
    makefile = (src / 'mm/Makefile').read_text()
    if 'virtgpu_idle_test' not in makefile:
        (src / 'mm/Makefile').write_text(makefile + '\nobj-y += virtgpu_idle_test/\n')

    # UML lays out its zones before it reads the early parameters: movablecore= would come too late
    arch = (src / 'arch/um/kernel/um_arch.c').read_text()
    copy = '\tstrscpy(boot_command_line, command_line, COMMAND_LINE_SIZE);\n'
    if 'parse_early_param' not in arch:
        assert arch.count('\tpaging_init();\n' + copy) == 1
        (src / 'arch/um/kernel/um_arch.c').write_text(arch.replace('\tpaging_init();\n' + copy, copy + '\tparse_early_param();\n\tpaging_init();\n'))

    # A CPU with AMX (some of GitHub's) has 11,008 bytes of FPU state, not 2,696, and takes them back only whole; UML keeps them on its stacks, so those grow too
    offsets = src / 'arch/x86/um/user-offsets.c'
    put(offsets, offsets.read_text().replace('DEFINE_LONGS(HOST_FP_SIZE, 2696);', 'DEFINE_LONGS(HOST_FP_SIZE, 11008);'))

    # An untouched page must fault at its next use, or it never looks used: UML leaves it executable, which x86 makes readable
    tlb = src / 'arch/um/kernel/tlb.c'
    old = '\t\t\tr = 0;\n\t\t\tw = 0;\n'
    text = tlb.read_text()
    if old + '\t\t\tx = 0;\n' not in text:
        assert text.count(old) == 1
        put(tlb, text.replace(old, old + '\t\t\tx = 0;\n'))

    init = work / 'init'
    subprocess.run(['gcc', '-O1', '-static', '-Wall', '-o', str(init), str(ROOT / 'tests/virtgpu_idle_uml/init.c')], check=True)
    put(work / 'initramfs.list', f'dir /dev 755 0 0\nnod /dev/console 600 0 0 c 5 1\ndir /proc 755 0 0\nfile /init {init} 755 0 0\n')
    config = CONFIG + [f'CONFIG_INITRAMFS_SOURCE="{work}/initramfs.list"']
    put(work / 'fragment', '\n'.join(config) + '\n')
    make = ['make', '-C', str(src), f'O={out}', 'ARCH=um', f'-j{a.jobs}']
    if not (out / '.config').exists():
        subprocess.run(make + ['tinyconfig', f'KCONFIG_ALLCONFIG={work}/fragment'], check=True, stdout=subprocess.DEVNULL)
    have = (out / '.config').read_text().splitlines()
    missing = [c for c in config if c not in have]
    if missing:
        sys.exit(f'not in the configuration: {missing}')
    build = subprocess.run(make + ['linux'], capture_output=True, text=True)
    sys.stderr.write('\n'.join(l for l in build.stderr.splitlines() if 'virtgpu' in l) + '\n')
    if build.returncode:
        sys.stderr.write(build.stderr[-4000:])
        return 1

    for name, mib in (('swap', 1024), ('file', 64), ('stream', 3072)):
        with open(work / name, 'wb') as f:
            f.truncate(mib << 20)
    ok = True
    for boot in BOOTS:
        if a.only not in (None, boot):
            continue
        p = subprocess.run(['timeout', '400', str(out / 'linux'), 'mem=1024M', 'movablecore=704M', f'ubda={work}/swap', f'ubdb={work}/file', f'ubdc={work}/stream', 'con=null', 'con0=null,fd:1',
                            'console=tty0', 'loglevel=5', 'panic=-1'] + [boot] * (boot != 'all'),
                           stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, env=dict(os.environ, TMPDIR=str(work)), text=True, errors='replace')
        print(p.stdout)
        ok &= 'DONE 0' in p.stdout and not re.search(r'FAIL|BUG|WARNING|Out of memory', p.stdout)
    return 0 if ok else 1


if __name__ == '__main__':
    sys.exit(main())
