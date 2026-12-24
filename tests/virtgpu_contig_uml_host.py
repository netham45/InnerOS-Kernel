#!/usr/bin/env python3
"""The virtio-gpu driver's screen pieces (virtgpu_contig.c) in a real kernel: a User-Mode Linux build of the pinned tree with the driver's own file and
tests/virtgpu_contig_uml/test.c, whose movable zone is fragmented with page cache, pinned pages and GPU blocks.

Usage: tests/virtgpu_contig_uml_host.py --source LINUX_TREE --work DIR [--jobs N]
  LINUX_TREE  an extracted copy of the pinned upstream commit (kernel/.upstream), e.g. `git -C vendor/lkl archive <pin> | tar x -C DIR`; files are added to it.
Exit status 0 = every check passed.  Run on kvmhost (1.5 GiB of memory, no VM).
"""
import argparse, os, subprocess, sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
FILES = {'virtgpu_contig.c': 'kernel/drivers/gpu/drm/virtio/virtgpu_contig.c', 'virtgpu_contig.h': 'kernel/drivers/gpu/drm/virtio/virtgpu_contig.h',
         'test.c': 'tests/virtgpu_contig_uml/test.c'}
CONFIG = ['CONFIG_64BIT=y', 'CONFIG_PRINTK=y', 'CONFIG_TTY=y', 'CONFIG_STDERR_CONSOLE=y', 'CONFIG_NULL_CHAN=y', 'CONFIG_BLOCK=y', 'CONFIG_SHMEM=y', 'CONFIG_TMPFS=y',
          'CONFIG_COMPACTION=y', 'CONFIG_MIGRATION=y', 'CONFIG_CMA=y', 'CONFIG_DEBUG_LIST=y', 'CONFIG_DEBUG_VM=y', 'CONFIG_DEBUG_ATOMIC_SLEEP=y', 'CONFIG_DEBUG_KERNEL=y']


def put(path, text):
    if not path.exists() or path.read_text() != text:
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(text)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--source', type=Path, required=True)
    ap.add_argument('--work', type=Path, required=True)
    ap.add_argument('--jobs', type=int, default=4)
    a = ap.parse_args()
    src, work = a.source.resolve(), a.work.resolve()
    out = work / 'kernel'
    out.mkdir(parents=True, exist_ok=True)

    for name, path in FILES.items():
        put(src / 'mm/virtgpu_contig_test' / name, (ROOT / path).read_text())
    put(src / 'mm/virtgpu_contig_test/Makefile', 'obj-y := virtgpu_contig.o test.o\n')
    makefile = (src / 'mm/Makefile').read_text()
    if 'virtgpu_contig_test' not in makefile:
        (src / 'mm/Makefile').write_text(makefile + '\nobj-y += virtgpu_contig_test/\n')

    # UML lays out its zones before it reads the early parameters: movablecore= would come too late
    arch = (src / 'arch/um/kernel/um_arch.c').read_text()
    copy = '\tstrscpy(boot_command_line, command_line, COMMAND_LINE_SIZE);\n'
    if 'parse_early_param' not in arch:
        assert arch.count('\tpaging_init();\n' + copy) == 1
        (src / 'arch/um/kernel/um_arch.c').write_text(arch.replace('\tpaging_init();\n' + copy, copy + '\tparse_early_param();\n\tpaging_init();\n'))

    put(work / 'fragment', '\n'.join(CONFIG) + '\n')
    make = ['make', '-C', str(src), f'O={out}', 'ARCH=um', f'-j{a.jobs}']
    if not (out / '.config').exists():
        subprocess.run(make + ['tinyconfig', f'KCONFIG_ALLCONFIG={work}/fragment'], check=True, stdout=subprocess.DEVNULL)
    have = (out / '.config').read_text().splitlines()
    missing = [c for c in CONFIG if c not in have]
    if missing:
        sys.exit(f'not in the configuration: {missing}')
    build = subprocess.run(make + ['linux'], capture_output=True, text=True)
    sys.stderr.write('\n'.join(l for l in build.stderr.splitlines() if 'virtgpu_contig' in l) + '\n')
    if build.returncode:
        sys.stderr.write(build.stderr[-4000:])
        return 1

    p = subprocess.run(['timeout', '200', str(out / 'linux'), 'mem=1408M', 'movablecore=1024M', 'con=null', 'con0=null,fd:1', 'console=tty0', 'loglevel=5', 'panic=-1'],
                       stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, env=dict(os.environ, TMPDIR=str(work)), text=True, errors='replace')
    print(p.stdout)
    bad = 'BUG' in p.stdout or 'WARNING' in p.stdout or 'FAIL' in p.stdout
    return 0 if 'DONE 0' in p.stdout and not bad else 1


if __name__ == '__main__':
    sys.exit(main())
