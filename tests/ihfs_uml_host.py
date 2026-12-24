#!/usr/bin/env python3
"""innerhostfs and binfmt_host in a real kernel: a User-Mode Linux build of the pinned tree with this repo's fs/innerhostfs over a stub host (tests/ihfs_uml/).

Usage: tests/ihfs_uml_host.py --source LINUX_TREE --work DIR [--jobs N]
  LINUX_TREE  an extracted copy of the pinned upstream commit (kernel/.upstream), e.g. `git -C vendor/lkl archive <pin> | tar x -C DIR`; files are added to it.
The output of the kernel is streamed; exit status 0 = every scenario passed.  Run on kvmhost (about 1 GiB of memory, no VM).
"""
import argparse, os, re, shutil, subprocess, sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
FILES = ['kernel/fs/innerhostfs/' + n for n in ('innerhostfs.c', 'innerhostfs.h', 'binfmt_host.c', 'hostx_elfscan.h', 'Kconfig', 'Makefile')]
ABI = 'kernel/arch/lkl/include/uapi/asm/host_ops.h'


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

    for name in FILES:
        text = (ROOT / name).read_text()
        if name.endswith('Kconfig'):
            text = re.sub(r'depends on LKL( &&)?', 'depends on', text).replace('\tdepends on\n', '')
        if name.endswith('Makefile'):
            text += 'obj-y += stub_host.o\n'
        put(src / name[len('kernel/'):], text)
    put(src / 'fs/innerhostfs/stub_host.c', (ROOT / 'tests/ihfs_uml/stub_host.c').read_text())
    abi = (ROOT / ABI).read_text()
    iovec = re.search(r'struct lkl_host_iovec \{.*?\};\n', abi, re.S).group(0)
    hostfs = abi[abi.index("/* ---- the host's file tree"):]
    hostfs = hostfs[:hostfs.index('};', hostfs.index('struct lkl_host_exec_request {')) + 3]
    put(src / 'arch/um/include/asm/hostfs.h', '#ifndef _ASM_UM_TEST_HOSTFS_H\n#define _ASM_UM_TEST_HOSTFS_H\n' + iovec + hostfs +
        'int lkl_host_fs_call(int operation, struct lkl_host_fs_request *request);\n'
        'int lkl_host_exec_call(int operation, struct lkl_host_exec_request *request);\n#endif\n')
    for name, line in (('fs/Kconfig', 'source "fs/innerhostfs/Kconfig"\n'), ('fs/Makefile', 'obj-y += innerhostfs/\n')):
        text = (src / name).read_text()
        if line not in text:
            (src / name).write_text(text + line)

    init = work / 'init'
    subprocess.run(['gcc', '-O1', '-static', '-Wall', '-o', str(init), str(ROOT / 'tests/ihfs_uml/init.c')], check=True)
    put(work / 'initramfs.list', f'dir /dev 755 0 0\nnod /dev/console 600 0 0 c 5 1\ndir /proc 755 0 0\ndir /mnt 755 0 0\nfile /init {init} 755 0 0\n')
    put(work / 'fragment', '\n'.join(['CONFIG_64BIT=y', 'CONFIG_PRINTK=y', 'CONFIG_TTY=y', 'CONFIG_STDERR_CONSOLE=y', 'CONFIG_NULL_CHAN=y',
                                      'CONFIG_BINFMT_ELF=y', 'CONFIG_PROC_FS=y', 'CONFIG_BLK_DEV_INITRD=y', 'CONFIG_FUTEX=y', 'CONFIG_POSIX_TIMERS=y',
                                      'CONFIG_MULTIUSER=y', 'CONFIG_NAMESPACES=y', 'CONFIG_USER_NS=y', 'CONFIG_INNERHOSTFS_FS=y', 'CONFIG_BINFMT_HOST=y',
                                      f'CONFIG_INITRAMFS_SOURCE="{work}/initramfs.list"']) + '\n')
    make = ['make', '-C', str(src), f'O={out}', 'ARCH=um', f'-j{a.jobs}']
    if not (out / '.config').exists():
        subprocess.run(make + ['tinyconfig', f'KCONFIG_ALLCONFIG={work}/fragment'], check=True, stdout=subprocess.DEVNULL)
    build = subprocess.run(make + ['linux'], capture_output=True, text=True)
    sys.stderr.write('\n'.join(l for l in build.stderr.splitlines() if 'innerhostfs' in l or 'binfmt_host' in l or 'error' in l.lower()) + '\n')
    if build.returncode:
        sys.stderr.write(build.stderr[-4000:])
        return 1

    env = dict(os.environ, TMPDIR=str(work))
    p = subprocess.Popen(['timeout', '150', str(out / 'linux'), 'mem=256M', 'con=null', 'con0=null,fd:1', 'console=tty0', 'loglevel=3', 'panic=-1'],
                         stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, env=env, text=True, errors='replace')
    done = None
    for line in p.stdout:
        print(line, end='', flush=True)
        if line.startswith('DONE '):
            done = int(line.split()[1])
    p.wait()
    return 0 if done == 0 else 1


if __name__ == '__main__':
    sys.exit(main())
