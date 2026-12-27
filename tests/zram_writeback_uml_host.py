#!/usr/bin/env python3
"""Cold memory goes on from zram to the swap disk, in a real kernel: a User-Mode Linux build of the pinned tree with this repo's zram driver and swap code (tests/zram_writeback_uml/).

Usage: tests/zram_writeback_uml_host.py --source LINUX_TREE --work DIR [--jobs N] [--only BOOT] [--kernel DIR]
  LINUX_TREE  an extracted copy of the pinned upstream commit (kernel/.upstream), e.g. `git -C vendor/lkl archive <pin> | tar x -C DIR`; files are added to it.
  --kernel    another version of this repo's kernel/ directory, to compare with (not for `race`)
Five boots: `cold`, `full`, `game` and `fill` with the driver as it is; `race` with every page cold at once, so that pages are freed, read and written while they are on their way.
Exit status 0 = every check passed.
"""
import argparse, os, re, subprocess, sys
from pathlib import Path

import swap_reclaim_uml_host

ROOT = Path(__file__).resolve().parents[1]
ZRAM = 'drivers/block/zram/zram_drv.c'
FILES = ['mm/' + n for n in ('memory.c', 'page_alloc.c', 'page_io.c', 'swap.h', 'swap_state.c', 'swapfile.c', 'swap_slots.c', 'vmscan.c')] + \
        ['include/linux/' + n for n in ('mm.h', 'mmu_notifier.h', 'sched.h', 'swap_disk.h')] + \
        ['drivers/block/zram/Kconfig', 'drivers/block/zram/zram_drv.h', ZRAM]
COLD = '#define ZRAM_COLD_SHARE\t1024\n'
CONFIG = ['CONFIG_CGROUPS=y', 'CONFIG_MEMCG=y', 'CONFIG_64BIT=y', 'CONFIG_PRINTK=y', 'CONFIG_BUG=y', 'CONFIG_TTY=y', 'CONFIG_STDERR_CONSOLE=y', 'CONFIG_NULL_CHAN=y', 'CONFIG_BINFMT_ELF=y', 'CONFIG_PROC_FS=y',
          'CONFIG_SYSFS=y', 'CONFIG_BLK_DEV_INITRD=y', 'CONFIG_FUTEX=y', 'CONFIG_POSIX_TIMERS=y', 'CONFIG_HIGH_RES_TIMERS=y', 'CONFIG_MULTIUSER=y', 'CONFIG_DEVTMPFS=y', 'CONFIG_SHMEM=y',
          'CONFIG_TMPFS=y', 'CONFIG_BLOCK=y', 'CONFIG_BLK_DEV=y', 'CONFIG_BLK_DEV_UBD=y', 'CONFIG_MD=y', 'CONFIG_BLK_DEV_DM=y', 'CONFIG_SWAP=y', 'CONFIG_COMPACTION=y', 'CONFIG_MIGRATION=y',
          'CONFIG_ADVISE_SYSCALLS=y', 'CONFIG_VM_EVENT_COUNTERS=y', 'CONFIG_ZRAM=y', 'CONFIG_ZRAM_BACKEND_ZSTD=y', 'CONFIG_ZRAM_DEF_COMP_ZSTD=y', 'CONFIG_ZRAM_WRITEBACK=y',
          'CONFIG_ZRAM_WRITEBACK_SWAP=y', 'CONFIG_DEBUG_KERNEL=y', 'CONFIG_PROVE_LOCKING=y', 'CONFIG_DEBUG_ATOMIC_SLEEP=y', 'CONFIG_DEBUG_LIST=y',
          'CONFIG_SLUB_DEBUG=y', 'CONFIG_SLUB_DEBUG_ON=y']

BOOTS = (('cold', '512M'), ('full', '512M'), ('game', '512M'), ('fill', '512M'), ('race', '256M'))


def put(path, text):
    if not path.exists() or path.read_text() != text:
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(text)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--source', type=Path, required=True)
    ap.add_argument('--work', type=Path, required=True)
    ap.add_argument('--jobs', type=int, default=2)
    ap.add_argument('--only', choices=[b[0] for b in BOOTS], help='one boot of them')
    ap.add_argument('--kernel', type=Path, default=ROOT / 'kernel')
    a = ap.parse_args()
    src, work = a.source.resolve(), a.work.resolve()
    out, test = work / 'kernel', ROOT / 'tests/zram_writeback_uml'
    out.mkdir(parents=True, exist_ok=True)

    swap_reclaim_uml_host.put_kernel(src, a.kernel, FILES)
    for shim in (ROOT / 'tests/swap_reclaim_uml/asm').iterdir():
        put(src / 'arch/um/include/asm' / shim.name, shim.read_text())

    init = work / 'init'
    subprocess.run(['gcc', '-O1', '-static', '-pthread', '-Wall', '-o', str(init), str(test / 'init.c')], check=True)
    put(work / 'initramfs.list', f'dir /dev 755 0 0\nnod /dev/console 600 0 0 c 5 1\ndir /proc 755 0 0\ndir /sys 755 0 0\nfile /init {init} 755 0 0\n')
    config = CONFIG + [f'CONFIG_INITRAMFS_SOURCE="{work}/initramfs.list"']
    put(work / 'fragment', '\n'.join(config) + '\n')
    make = ['make', '-C', str(src), f'O={out}', 'ARCH=um', f'-j{a.jobs}']
    if not (out / '.config').exists():
        subprocess.run(make + ['tinyconfig', f'KCONFIG_ALLCONFIG={work}/fragment'], check=True, stdout=subprocess.DEVNULL)
    have = (out / '.config').read_text().splitlines()
    missing = [c for c in config if c not in have]
    if missing:
        sys.exit(f'not in the configuration: {missing}')

    driver, ok = (a.kernel / ZRAM).read_text(), True
    for name, mem in BOOTS:
        if a.only not in (None, name):
            continue
        assert name != 'race' or driver.count(COLD) == 1
        put(src / ZRAM, driver if name != 'race' else driver.replace(COLD, '#define ZRAM_COLD_SHARE\t1\n'))
        build = subprocess.run(make + ['linux'], capture_output=True, text=True)
        print(''.join(line + '\n' for line in build.stderr.splitlines() if 'zram' in line or 'swapfile' in line))
        if build.returncode:
            sys.stderr.write(build.stderr[-6000:])
            return 1
        disk = work / 'swap.img'
        with open(disk, 'wb') as f:
            f.truncate(1 << 30)
        p = subprocess.run(['timeout', '600', str(out / 'linux'), f'mem={mem}', f'ubd0={disk}', 'con=null', 'con0=null,fd:1', 'console=tty0', 'loglevel=5', 'panic=-1', name],
                           stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, env=dict(os.environ, TMPDIR=str(work)), text=True, errors='replace')
        print(p.stdout)
        ok &= f'DONE {name} 0' in p.stdout and not re.search(r'FAIL|BUG|WARNING|INFO:|Out of memory|Call Trace', p.stdout)
    return 0 if ok else 1


if __name__ == '__main__':
    sys.exit(main())
