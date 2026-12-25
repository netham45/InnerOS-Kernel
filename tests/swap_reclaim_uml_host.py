#!/usr/bin/env python3
"""Programs swapped out while a game fills memory, in a real kernel: a User-Mode Linux build of the pinned tree with this repo's reclaim, swap and page-fault code
(mm/) and its virtio_blk.c, on a disk as fast as the console's (tests/swap_reclaim_uml/).

Usage: tests/swap_reclaim_uml_host.py --source LINUX_TREE --work DIR [--jobs N] [--kernel DIR] [--measure]
  LINUX_TREE  an extracted copy of the pinned upstream commit (kernel/.upstream), e.g. `git -C vendor/lkl archive <pin> | tar x -C DIR`; files are added to it.
  --kernel    another version of this repo's kernel/ directory, to compare with
  --measure   print the times without judging them
Exit status 0 = every check passed.  Four minutes with the build, 2 CPUs, 2 GiB of memory.
"""
import argparse, os, re, subprocess, sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
FILES = ['mm/' + n for n in ('filemap.c', 'memory.c', 'page_alloc.c', 'page_io.c', 'swap.h', 'swap_state.c', 'swapfile.c', 'swap_slots.c', 'vmscan.c')] + \
        ['include/linux/' + n for n in ('mm.h', 'mmu_notifier.h', 'sched.h', 'swap_disk.h')] + ['drivers/block/virtio_blk.c', 'block/blk-settings.c']
CONFIG = ['CONFIG_64BIT=y', 'CONFIG_PRINTK=y', 'CONFIG_TTY=y', 'CONFIG_STDERR_CONSOLE=y', 'CONFIG_NULL_CHAN=y', 'CONFIG_BINFMT_ELF=y', 'CONFIG_PROC_FS=y',
          'CONFIG_BLK_DEV_INITRD=y', 'CONFIG_FUTEX=y', 'CONFIG_POSIX_TIMERS=y', 'CONFIG_HIGH_RES_TIMERS=y', 'CONFIG_MULTIUSER=y', 'CONFIG_DEVTMPFS=y', 'CONFIG_SHMEM=y',
          'CONFIG_TMPFS=y', 'CONFIG_BLOCK=y', 'CONFIG_BLK_DEV=y', 'CONFIG_BLK_WBT=y', 'CONFIG_BLK_WBT_MQ=y', 'CONFIG_SWAP=y', 'CONFIG_COMPACTION=y', 'CONFIG_MIGRATION=y',
          'CONFIG_ADVISE_SYSCALLS=y', 'CONFIG_VM_EVENT_COUNTERS=y', 'CONFIG_VIRTIO_UML=y', 'CONFIG_VIRTIO_BLK=y',
          'CONFIG_SCHEDSTATS=y']
LIMIT_US = 100000    # no thread waits longer than this for a lock or a page, whoever else is being swapped out
LOCK_P99_US = 1000   # and the game's other thread isn't held up at all in 99 of 100 rounds, while six of its threads reclaim (2 to 14 ms when they did it under its locks)


def put(path, text):
    """Leaves an unchanged file alone, so make does too.  Returns whether it changed."""
    if path.exists() and path.read_text() == text:
        return False
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(text)
    return True


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--source', type=Path, required=True)
    ap.add_argument('--work', type=Path, required=True)
    ap.add_argument('--jobs', type=int, default=2)
    ap.add_argument('--kernel', type=Path, default=ROOT / 'kernel')
    ap.add_argument('--measure', action='store_true')
    a = ap.parse_args()
    src, work = a.source.resolve(), a.work.resolve()
    out, test = work / 'kernel', ROOT / 'tests/swap_reclaim_uml'
    out.mkdir(parents=True, exist_ok=True)

    for name in FILES:
        if (a.kernel / name).exists():
            put(src / name, (a.kernel / name).read_text())
    for shim in (test / 'asm').iterdir():
        put(src / 'arch/um/include/asm' / shim.name, shim.read_text())
    put(src / 'mm/swap_reclaim_test/disk.c', (test / 'disk.c').read_text())
    put(src / 'mm/swap_reclaim_test/Makefile', 'obj-y := disk.o\n')
    makefile = (src / 'mm/Makefile').read_text()
    if 'swap_reclaim_test' not in makefile:
        (src / 'mm/Makefile').write_text(makefile + '\nobj-y += swap_reclaim_test/\n')

    # UML lays out its zones before it reads the early parameters: movablecore= would come too late
    arch = (src / 'arch/um/kernel/um_arch.c').read_text()
    copy = '\tstrscpy(boot_command_line, command_line, COMMAND_LINE_SIZE);\n'
    if 'parse_early_param' not in arch:
        assert arch.count('\tpaging_init();\n' + copy) == 1
        (src / 'arch/um/kernel/um_arch.c').write_text(arch.replace('\tpaging_init();\n' + copy, copy + '\tparse_early_param();\n\tpaging_init();\n'))

    init = work / 'init'
    subprocess.run(['gcc', '-O1', '-static', '-pthread', '-Wall', '-o', str(init), str(test / 'init.c')], check=True)
    put(work / 'initramfs.list', f'dir /dev 755 0 0\nnod /dev/console 600 0 0 c 5 1\ndir /proc 755 0 0\nfile /init {init} 755 0 0\n')
    config = CONFIG + [f'CONFIG_INITRAMFS_SOURCE="{work}/initramfs.list"']
    changed = put(work / 'fragment', '\n'.join(config) + '\n')
    make = ['make', '-C', str(src), f'O={out}', 'ARCH=um', f'-j{a.jobs}']
    if changed or not (out / '.config').exists():
        subprocess.run(make + ['tinyconfig', f'KCONFIG_ALLCONFIG={work}/fragment'], check=True, stdout=subprocess.DEVNULL)
    have = (out / '.config').read_text().splitlines()
    missing = [c for c in config if c not in have]
    if missing:
        sys.exit(f'not in the configuration: {missing}')
    build = subprocess.run(make + ['linux'], capture_output=True, text=True)
    if build.returncode:
        sys.stderr.write(build.stderr[-6000:])
        return 1

    p = subprocess.run(['timeout', '300', 'setarch', '-R', str(out / 'linux'), 'mem=704M', 'movablecore=528M', 'con=null', 'con0=null,fd:1', 'console=tty0', 'loglevel=5', 'panic=-1'],
                       stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, env=dict(os.environ, TMPDIR=str(work)), text=True, errors='replace',
                       start_new_session=True)    # a panicking UML kernel kills its process group
    print(p.stdout)
    ok = 'DONE 0' in p.stdout and not re.search(r'FAIL|BUG|WARNING|Out of memory', p.stdout)
    if not a.measure:
        waits = re.findall(r'RESULT (\S+ (?:lock|grow|swapin)) .*max_us=(\d+)', p.stdout)
        ok = ok and len(waits) == 6
        for what, us in waits:
            if int(us) > LIMIT_US:
                print(f'FAIL {what}: longest wait {us} us, limit {LIMIT_US}')
                ok = False
        p99 = re.search(r'RESULT six-threads lock .*p99_us=(\d+)', p.stdout)
        if p99 and int(p99.group(1)) > LOCK_P99_US:
            print(f'FAIL six-threads lock: 99 of 100 waits up to {p99.group(1)} us, limit {LOCK_P99_US}')
            ok = False
    return 0 if ok else 1


if __name__ == '__main__':
    sys.exit(main())
