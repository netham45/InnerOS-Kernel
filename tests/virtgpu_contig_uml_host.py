#!/usr/bin/env python3
"""The virtio-gpu driver's screen buffers (virtgpu_contig.c) in a real kernel: a User-Mode Linux build of the pinned tree with the driver's own file, this repo's
PF_MEMALLOC_NOCMA, and tests/virtgpu_contig_uml/test.c, whose movable zone is full of page cache, pinned pages and GPU blocks.

Usage: tests/virtgpu_contig_uml_host.py --source LINUX_TREE --work DIR [--jobs N]
  LINUX_TREE  an extracted copy of the pinned upstream commit (kernel/.upstream), e.g. `git -C vendor/lkl archive <pin> | tar x -C DIR`; files are added to it.
Exit status 0 = every check passed.  Run on kvmhost (2 GiB of memory, no VM).
"""
import argparse, os, re, subprocess, sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
FILES = {'virtgpu_contig.c': 'kernel/drivers/gpu/drm/virtio/virtgpu_contig.c', 'virtgpu_contig.h': 'kernel/drivers/gpu/drm/virtio/virtgpu_contig.h',
         'test.c': 'tests/virtgpu_contig_uml/test.c'}
CONFIG = ['CONFIG_64BIT=y', 'CONFIG_PRINTK=y', 'CONFIG_TTY=y', 'CONFIG_STDERR_CONSOLE=y', 'CONFIG_NULL_CHAN=y', 'CONFIG_BLOCK=y', 'CONFIG_SHMEM=y', 'CONFIG_TMPFS=y',
          'CONFIG_BLK_DEV=y', 'CONFIG_BLK_DEV_RAM=y', 'CONFIG_SWAP=y', 'CONFIG_EXT2_FS=y', 'CONFIG_BLK_DEV_RAM_COUNT=2', 'CONFIG_BLK_DEV_RAM_SIZE=1048576', 'CONFIG_COMPACTION=y', 'CONFIG_MIGRATION=y', 'CONFIG_CMA=y', 'CONFIG_CMA_AREAS=16', 'CONFIG_IDLE_PAGE_TRACKING=y', 'CONFIG_PAGE_IDLE_FLAG=y', 'CONFIG_PROC_FS=y', 'CONFIG_SYSFS=y', 'CONFIG_DEBUG_LIST=y', 'CONFIG_DEBUG_VM=y', 'CONFIG_DEBUG_ATOMIC_SLEEP=y', 'CONFIG_DEBUG_KERNEL=y']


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

    # The allocator's side of PF_MEMALLOC_NOCMA: the lines of this repo's kernel, in place of the pinned tree's
    for name, old, new in (
            ('include/linux/sched.h', r'#define PF__HOLE__00010000\t0x00010000\n', r'#define PF_MEMALLOC_NOCMA\t0x00010000.*\n'),
            ('mm/page_alloc.c', r'\tif \(gfp_migratetype\(gfp_mask\) == MIGRATE_MOVABLE\)\n(?=\t\talloc_flags \|= ALLOC_CMA;)',
             r'\tif \(gfp_migratetype\(gfp_mask\) == MIGRATE_MOVABLE && .*\n(?=\t\talloc_flags \|= ALLOC_CMA;)'),
            ('mm/page_alloc.c', r'\tif \(likely\(pcp_allowed_order\(order\)\)\) \{\n(?=\t\tpage = rmqueue_pcplist)',
             r'\tif \(likely\(pcp_allowed_order\(order\) &&\n.*\n(?=\t\tpage = rmqueue_pcplist)')):
        ours = re.findall(new, (ROOT / 'kernel' / name).read_text())
        assert len(ours) == 1, (name, new)
        text = (src / name).read_text()
        if ours[0] not in text:
            text, n = re.subn(old, lambda _: ours[0], text)
            assert n == 1, (name, old)
            put(src / name, text)
    text = (src / 'mm/page_alloc.c').read_text()
    # what __GFP_NORETRY means for it
    move = re.search(r'\n/\*\n \* LKL: a page to move @src to.*?\n}\n', (ROOT / 'kernel/mm/page_alloc.c').read_text(), re.S).group(0)
    text = re.sub(r'\n/\*\n \* LKL: a page to move @src to.*?\n}\n', '', text, flags=re.S)
    before = '\n/*\n * [start, end) must belong to a single zone.\n'
    assert text.count(before) == 1
    text = text.replace(before, move + before)
    for part in (r'\nint __alloc_contig_migrate_range\(.*?\n}\n', r'\nint alloc_contig_range_noprof\(.*?\n}\n'):
        ours = re.findall(part, (ROOT / 'kernel/mm/page_alloc.c').read_text(), re.S)
        assert len(ours) == 1, part
        text, n = re.subn(part, lambda _: ours[0], text, flags=re.S)
        assert n == 1, part
    put(src / 'mm/page_alloc.c', text)
    # what it drops and what it copies
    part = r'\n(?:/\*\n \* LKL: page cache in use stays(?:(?!\*/).)*\*/\n)?unsigned int reclaim_clean_pages_from_list\(.*?\n}\n'
    ours = re.findall(part, (ROOT / 'kernel/mm/vmscan.c').read_text(), re.S)
    assert len(ours) == 1, part
    vmscan, n = re.subn(part, lambda _: ours[0], (src / 'mm/vmscan.c').read_text(), flags=re.S)
    assert n == 1, part
    put(src / 'mm/vmscan.c', vmscan)
    # how it moves them
    part = r'\nstatic int migrate_pages_batch\(.*?\n}\n'
    ours = re.findall(part, (ROOT / 'kernel/mm/migrate.c').read_text(), re.S)
    assert len(ours) == 1, part
    migrate, n = re.subn(part, lambda _: ours[0], (src / 'mm/migrate.c').read_text(), flags=re.S)
    assert n == 1, part
    put(src / 'mm/migrate.c', migrate)
    ours = re.search(r'\n/\*\n \* LKL: alloc_contig_range for one movable pageblock.*?\n}\n', (ROOT / 'kernel/mm/page_alloc.c').read_text(), re.S).group(0)
    after = 'EXPORT_SYMBOL(alloc_contig_range_noprof);\n'
    assert text.count(after) == 1
    if ours not in text:
        text = re.sub(r'\n/\*(?:\n \*)? LKL: alloc_contig_range for one movable pageblock.*?\n}\n', '', text, flags=re.S)
        put(src / 'mm/page_alloc.c', text.replace(after, after + ours + '\n', 1))
    mem = (src / 'arch/um/kernel/mem.c').read_text()
    if 'virtio_gpu_contig_reserve' not in mem:
        zones = '\tfree_area_init(max_zone_pfn);\n'
        assert mem.count(zones) == 1
        mem = mem.replace(zones, zones + '\tvirtio_gpu_contig_reserve();\n').replace('void __init paging_init(void)', 'void virtio_gpu_contig_reserve(void);\nvoid __init paging_init(void)')
        put(src / 'arch/um/kernel/mem.c', mem)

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

    p = subprocess.run(['timeout', '200', str(out / 'linux'), 'mem=1920M', 'movablecore=1536M', 'lkl_screen=3840x2160', 'con=null', 'con0=null,fd:1', 'console=tty0', 'loglevel=5', 'panic=-1'],
                       stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, env=dict(os.environ, TMPDIR=str(work)), text=True, errors='replace')
    print(p.stdout)
    bad = 'BUG' in p.stdout or 'WARNING' in p.stdout or 'FAIL' in p.stdout
    return 0 if 'DONE 0' in p.stdout and not bad else 1


if __name__ == '__main__':
    sys.exit(main())
