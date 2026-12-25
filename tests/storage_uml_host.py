#!/usr/bin/env python3
"""The guest's disks when the console suspends, closes or powers off the app, in a real kernel: a User-Mode Linux build of the pinned tree with this repo's
kernel/arch/lkl/kernel/storage.c, fs/super.c and loop.c, on disks that lose what was not flushed (tests/storage_uml/).  Every order of the events is played on btrfs, ext4 and
ext4 in a file while programs write; then the disks are cut off and compared, without recovery, with what had been written.

Usage: tests/storage_uml_host.py --source LINUX_TREE --work DIR [--jobs N]
  LINUX_TREE  an extracted copy of the pinned upstream commit (kernel/.upstream), e.g. `git -C vendor/lkl archive <pin> | tar x -C DIR`; files are added to it.
Needs mkfs.btrfs and mkfs.ext4.  Exit status 0 = every check passed.  Run on GitHub or kvmhost (2 GiB of memory, no VM).
"""
import argparse, os, re, subprocess, sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
CONFIG = ['CONFIG_64BIT=y', 'CONFIG_PRINTK=y', 'CONFIG_TTY=y', 'CONFIG_STDERR_CONSOLE=y', 'CONFIG_NULL_CHAN=y', 'CONFIG_BINFMT_ELF=y', 'CONFIG_PROC_FS=y',
          'CONFIG_BLK_DEV_INITRD=y', 'CONFIG_FUTEX=y', 'CONFIG_POSIX_TIMERS=y', 'CONFIG_HIGH_RES_TIMERS=y', 'CONFIG_MULTIUSER=y', 'CONFIG_DEVTMPFS=y', 'CONFIG_SHMEM=y',
          'CONFIG_TMPFS=y', 'CONFIG_BLOCK=y', 'CONFIG_BLK_DEV=y', 'CONFIG_BLK_DEV_LOOP=y', 'CONFIG_HOSTFS=y', 'CONFIG_EXT4_FS=y', 'CONFIG_BTRFS_FS=y',
          'CONFIG_DEBUG_KERNEL=y', 'CONFIG_DEBUG_LIST=y', 'CONFIG_DEBUG_ATOMIC_SLEEP=y']
SHIM = '''static inline long lkl_cpu_get(void) { return 0; }
static inline void lkl_cpu_put(void) { }
static inline struct task_struct *lkl_external_syscall_task(bool create, int *err) { return current; }
static inline void switch_to_host_task(struct task_struct *task) { }
u32 lkl_storage_want(int freeze);
long lkl_storage_kick(void);
int lkl_storage_answer(u32 ticket);
'''
RESULTS = 19


def put(path, text):
    if not path.exists() or path.read_text() != text:
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(text)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--source', type=Path, required=True)
    ap.add_argument('--work', type=Path, required=True)
    ap.add_argument('--jobs', type=int, default=2)
    a = ap.parse_args()
    src, work = a.source.resolve(), a.work.resolve()
    out, test = work / 'kernel', ROOT / 'tests/storage_uml'
    out.mkdir(parents=True, exist_ok=True)

    for name in ('fs/super.c', 'drivers/block/loop.c'):
        put(src / name, (ROOT / 'kernel' / name).read_text())
    # what the launcher's thread needs to enter this repo's kernel
    storage, n = re.subn(r'#include <asm/(cpu|external_tasks|sched)\.h>\n', '', (ROOT / 'kernel/arch/lkl/kernel/storage.c').read_text())
    assert n == 3
    includes = storage.rindex('#include <linux/')
    includes = storage.index('\n', includes) + 1
    put(src / 'fs/storage_test/storage.c', storage[:includes] + SHIM + storage[includes:])
    put(src / 'fs/storage_test/disk.c', (test / 'disk.c').read_text())
    put(src / 'fs/storage_test/Makefile', 'obj-y := storage.o disk.o\n')
    makefile = (src / 'fs/Makefile').read_text()
    if 'storage_test' not in makefile:
        (src / 'fs/Makefile').write_text(makefile + '\nobj-y += storage_test/\n')
    # btrfs brings RAID 6, whose table names SSE and AVX code that a User-Mode Linux does not build
    algos = (src / 'lib/raid6/algos.c').read_text()
    put(src / 'lib/raid6/algos.c', algos.replace('#ifdef CONFIG_X86_64\n', '#if 0\n'))

    for name, mib, mkfs in (('btrfs', 256, ['mkfs.btrfs', '-q', '-f']), ('ext4', 256, ['mkfs.ext4', '-q', '-F']), ('image', 32, ['mkfs.ext4', '-q', '-F'])):
        image = work / f'{name}.img'
        image.unlink(missing_ok=True)
        with open(image, 'wb') as f:
            f.truncate(mib << 20)
        subprocess.run([*mkfs, str(image)], check=True, env=dict(os.environ, PATH=os.environ['PATH'] + ':/usr/sbin:/sbin'))

    init = work / 'init'
    subprocess.run(['gcc', '-O1', '-static', '-Wall', f'-DWORK="{work}"', '-o', str(init), str(test / 'init.c')], check=True)
    dirs = ''.join(f'dir /{d} 755 0 0\n' for d in ('dev', 'proc', 'host', 'root', 'stick', 'image', 'cut', 'cut2'))
    put(work / 'initramfs.list', dirs + f'nod /dev/console 600 0 0 c 5 1\nfile /init {init} 755 0 0\n')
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
    sys.stderr.write('\n'.join(l for l in build.stderr.splitlines() if 'storage_test' in l or 'super.c' in l) + '\n')
    if build.returncode:
        sys.stderr.write(build.stderr[-6000:])
        return 1

    p = subprocess.run(['timeout', '300', str(out / 'linux'), 'mem=1200M', 'con=null', 'con0=null,fd:1', 'console=tty0', 'loglevel=5', 'panic=-1'],
                       stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, env=dict(os.environ, TMPDIR=str(work)), text=True, errors='replace')
    print(p.stdout)
    ok = 'DONE 0' in p.stdout and p.stdout.count(' PASS') == RESULTS and not re.search(r'FAIL|BUG|WARNING|Out of memory', p.stdout)
    return 0 if ok else 1


if __name__ == '__main__':
    sys.exit(main())
