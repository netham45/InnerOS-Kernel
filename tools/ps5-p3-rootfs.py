#!/usr/bin/env python3
"""Build the P3 root disk image of the PS5 LKL core (offline, no root needed).

  tools/ps5-p3-rootfs.py [--init init|faults|spawn|battery] [--battery-diag] [--size-mib MIB] [--out build/ps5core-p3] [--image NAME] [--cc gcc]

1. compiles fixtures/ps5/p3_init.c and fixtures/ps5/p3_faults.c (freestanding static ELFs, no libc),
2. stages a tree: /sbin/init (the chosen ELF), empty /dev /proc /sys /tmp /run /root /mnt,
3. creates an ext4 image (label PS5P3, no journal) with `mke2fs -d`, fixes owners to 0:0 with debugfs,
4. validates with `e2fsck -fn` and `debugfs -R 'ls -l /sbin'`,
5. prints the image path, size (a multiple of 512) and sha256.

The output is deterministic (fixed timestamps, uuid, hash seed, pinned mke2fs.conf): two builds give the same sha256.
Artifacts: <out>/root.img (init), root-faults.img, root-spawn.img, root-battery.img;
--init battery --battery-diag adds two signal/timer checks in root-battery-diag.img,
without modifying root-battery.img or the existing battery binary manifest.
"""
import argparse
import hashlib
import os
import shutil
import subprocess
import sys
import json
import shlex
from urllib.request import urlopen
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
EPOCH = 1700000000
UUID = '50533350-3350-4533-8050-533350335033'     # fixed
HASH_SEED = '50533351-3351-4533-8051-533350335033'
LABEL = 'PS5P3'
BUSYBOX_URL = 'https://busybox.net/downloads/binaries/1.35.0-x86_64-linux-musl/busybox'
BUSYBOX_SHA256 = '6e123e7f3202a8c1e9b1f94d8941580a25135382b99e8d3e34fb858bba311348'
DYNAMIC_TRUE = {
    '/usr/bin/true': ('bin/true', '8a63c98320173f79e263115e10cefc170155e47d1fd4b5a70e4429d2699cae28'),
    '/lib64/ld-linux-x86-64.so.2': ('lib64/ld-linux-x86-64.so.2', '5fc0940888e9d2e1a00e66d6b1a559c36364ee867683652e1074fa576952cc3f'),
    '/lib/x86_64-linux-gnu/libc.so.6': ('lib/x86_64-linux-gnu/libc.so.6', '755a371e86cc9f564ab54f66140747700fb0a103f698f659f2060f707897e09a'),
}
CFLAGS = ['-O1', '-static', '-nostdlib', '-ffreestanding', '-fno-stack-protector', '-fno-builtin', '-mgeneral-regs-only',
          '-fno-asynchronous-unwind-tables', '-fcf-protection=none', '-Wall', '-Wextra', '-Werror',
          '-Wl,--build-id=none', '-Wl,-z,noexecstack', '-Wl,-z,noseparate-code', '-s']
MKE2FS_CONF = """[defaults]
\tblocksize = 4096
\tinode_size = 256
\tinode_ratio = 16384
\tlazy_itable_init = false
[fs_types]
\text4 = {
\t\tfeatures = ext_attr,dir_index,filetype,sparse_super,large_file,extent,huge_file,flex_bg,dir_nlink,extra_isize,metadata_csum
\t}
"""
# LD_PRELOAD shim: mke2fs 1.47.0 ignores E2FSPROGS_FAKE_TIME/SOURCE_DATE_EPOCH for the superblock and inode times, so the
# tool pins the wall clock of mke2fs/debugfs/e2fsck itself.
FAKETIME_C = """#define _GNU_SOURCE
#include <sys/time.h>
#include <time.h>
#define T %d
time_t time(time_t *t) { if (t) *t = T; return T; }
int gettimeofday(struct timeval *tv, void *tz) { (void)tz; if (tv) { tv->tv_sec = T; tv->tv_usec = 0; } return 0; }
int clock_gettime(clockid_t c, struct timespec *ts) { (void)c; ts->tv_sec = T; ts->tv_nsec = 0; return 0; }
"""
# (path, mode) of the staged tree; every inode ends up uid/gid 0.
DIRS = [('dev', 0o755), ('proc', 0o555), ('sys', 0o555), ('tmp', 0o1777), ('run', 0o755), ('root', 0o700), ('mnt', 0o755), ('sbin', 0o755)]


def run(cmd, **kw):
    r = subprocess.run(cmd, capture_output=True, text=True, **kw)
    return r


def need(cmd, what, **kw):
    r = run(cmd, **kw)
    if r.returncode != 0:
        sys.exit('%s failed (%d):\n%s%s' % (what, r.returncode, r.stdout, r.stderr))
    return r


def sha256(path):
    h = hashlib.sha256()
    with open(path, 'rb') as f:
        for blk in iter(lambda: f.read(1 << 20), b''):
            h.update(blk)
    return h.hexdigest()


def build_elfs(out, cc, spawn=False):
    elfs = {}
    names = ('p3_init', 'p3_faults') + (('p3_spawn_init', 'p3_hello') if spawn else ())
    for name in names:
        dst = out / name
        need([cc, *CFLAGS, '-o', str(dst), str(ROOT / 'fixtures/ps5' / (name + '.c'))], 'compile ' + name)
        elfs[name] = dst
    return elfs


def stage_tree(stage, init_elf, hello_elf=None):
    if stage.exists():
        shutil.rmtree(stage)
    stage.mkdir(parents=True)
    for d, mode in DIRS:
        (stage / d).mkdir()
    shutil.copyfile(init_elf, stage / 'sbin/init')
    (stage / 'sbin/init').chmod(0o755)
    if hello_elf is not None:
        shutil.copyfile(hello_elf, stage / 'sbin/p3_hello')
        (stage / 'sbin/p3_hello').chmod(0o755)
    for d, mode in DIRS:
        (stage / d).chmod(mode)
    for p in [stage, *stage.rglob('*')]:
        os.utime(p, (EPOCH, EPOCH), follow_symlinks=False)


def build_faketime(out, cc):
    src = out / 'p3_faketime.c'
    so = out / 'p3_faketime.so'
    src.write_text(FAKETIME_C % EPOCH)
    need([cc, '-O1', '-shared', '-fPIC', '-o', str(so), str(src)], 'compile faketime shim')
    return so


def build_image(img, stage, size, conf, shim, spawn=False, battery=False):
    if img.exists():
        img.unlink()
    with open(img, 'wb') as f:
        f.truncate(size)
    env = dict(os.environ, MKE2FS_CONFIG=str(conf), E2FSPROGS_FAKE_TIME=str(EPOCH), SOURCE_DATE_EPOCH=str(EPOCH), TZ='UTC', LD_PRELOAD=str(shim))
    need(['mke2fs', '-q', '-t', 'ext4', '-O', '^has_journal', '-b', '4096', '-m', '0', '-L', LABEL, '-U', UUID,
          '-E', 'hash_seed=%s,root_owner=0:0,lazy_itable_init=0,nodiscard' % HASH_SEED,
          '-d', str(stage), '-F', str(img)], 'mke2fs', env=env)
    # The staged inodes belong to the build user and carry the real ctime/atime of the copy (mke2fs -d takes them from
    # stat): set uid/gid 0 and every timestamp explicitly.
    cmds = []
    paths = (['/'] + ['/' + d for d, _ in DIRS] + ['/sbin/init'] +
             (['/sbin/p3_hello'] if spawn else []))
    if battery:
        paths = ['/'] + ['/' + str(p.relative_to(stage)) for p in sorted(stage.rglob('*'))]
    for p in paths:
        cmds += ['sif %s uid 0' % p, 'sif %s gid 0' % p]
        cmds += ['sif %s %s @%d' % (p, f, EPOCH) for f in ('atime', 'ctime', 'mtime', 'crtime')]
    script = img.with_suffix('.debugfs')
    script.write_text('\n'.join(cmds) + '\n')
    r = run(['debugfs', '-w', '-f', str(script), str(img)], env=env)
    script.unlink()
    if r.returncode != 0 or 'Cannot' in r.stderr or 'rror' in r.stderr.replace('debugfs 1.', ''):
        sys.exit('debugfs owner fix failed:\n%s%s' % (r.stdout, r.stderr))


def validate(img, size):
    fsck = run(['e2fsck', '-fn', str(img)])
    if fsck.returncode != 0:
        sys.exit('e2fsck -fn failed (%d):\n%s%s' % (fsck.returncode, fsck.stdout, fsck.stderr))
    ls = need(['debugfs', '-R', 'ls -l /sbin', str(img)], 'debugfs ls')
    if 'init' not in ls.stdout:
        sys.exit('debugfs: /sbin/init not found:\n' + ls.stdout)
    if size % 512 != 0:
        sys.exit('image size %d is not a multiple of 512' % size)
    return fsck.stdout, ls.stdout


def battery_busybox(out):
    path = out / 'battery-deps/busybox'
    path.parent.mkdir(parents=True, exist_ok=True)
    if not path.is_file():
        with urlopen(BUSYBOX_URL, timeout=30) as response, path.open('wb') as dst:
            shutil.copyfileobj(response, dst)
    if sha256(path) != BUSYBOX_SHA256:
        raise ValueError('static BusyBox SHA-256 mismatch: ' + str(path))
    return path


def stage_battery(stage, out, cc):
    stage.mkdir(parents=True, exist_ok=True)
    for d, mode in DIRS + [('bin', 0o755), ('bat', 0o755), ('bat/bin', 0o755),
                           ('lib', 0o755), ('lib/x86_64-linux-gnu', 0o755), ('lib64', 0o755)]:
        (stage / d).mkdir(parents=True, exist_ok=True)
        (stage / d).chmod(mode)
    src = ROOT / 'fixtures/ps5/battery'
    binaries = {
        stage / 'sbin/init': (ROOT / 'fixtures/ps5/p3_battery_init.c', ['-pthread']),
        stage / 'bat/bin/linux_cases': (src / 'helpers/linux_cases.c', ['-pthread']),
        stage / 'bat/bin/fault_runner': (src / 'helpers/fault_runner.c', []),
        stage / 'bat/bin/p3_faults': (ROOT / 'fixtures/ps5/p3_faults.c', CFLAGS),
    }
    for dest, (source, flags) in binaries.items():
        need([cc, *(flags if source.name == 'p3_faults.c' else
                    ['-O1', '-static', '-Wall', '-Wextra', '-Werror', '-Wl,--build-id=none', *flags]),
              '-o', str(dest), str(source)], 'compile ' + source.name)
        dest.chmod(0o755)
    shutil.copyfile(battery_busybox(out), stage / 'bin/busybox')
    (stage / 'bin/busybox').chmod(0o755)
    applets = ('sh ls cat cp mv rm mkdir dd md5sum sha256sum wc sort grep sed awk tr head tail '
               'mkfifo kill sleep timeout sync mount umount stat ln touch chmod id uname date seq '
               'expr test xargs ps free df find od hexdump cmp diff tar gzip false nohup env').split()
    for applet in applets:
        (stage / 'bin' / applet).symlink_to('busybox')
    # exec_txtbsy_leak copies /bin/true under a random name. A BusyBox multicall
    # applet cannot survive that rename; this deliberately exercises PT_INTERP.
    for source, (dest, digest) in DYNAMIC_TRUE.items():
        if sha256(Path(source)) != digest:
            raise ValueError('dynamic true dependency SHA-256 mismatch: ' + source)
        shutil.copyfile(source, stage / dest)
        (stage / dest).chmod(0o755)
    for name in ('run.sh', 'shell_tests.sh'):
        shutil.copyfile(src / name, stage / 'bat' / name)
        (stage / 'bat' / name).chmod(0o755)
    manifest = out / 'battery-bin/manifest.json'
    document = json.loads(manifest.read_text()) if manifest.is_file() else {'entries': []}
    entries = document.get('entries') if isinstance(document, dict) else document
    if not isinstance(entries, list):
        raise ValueError('battery manifest entries must be a JSON array')
    rows, checks = [], []
    for item in entries:
        name, target = item['name'], item['path']
        if not name.replace('_', '').replace('-', '').isalnum() or target != '/bat/bin/' + name:
            raise ValueError('unsafe battery name/path: %s %s' % (name, target))
        if item['class'] not in ('fixture', 'ltp', 'shell'):
            raise ValueError('unsafe battery class: %s' % item['class'])
        source = out / 'battery-bin/bin' / name
        if not source.is_file():
            raise FileNotFoundError(source)
        if item.get('sha256') and sha256(source) != item['sha256']:
            raise ValueError('manifest checksum mismatch: %s' % name)
        dest = stage / target.lstrip('/')
        shutil.copyfile(source, dest)
        dest.chmod(0o755)
        args = [str(x) for x in item.get('argv', [])]
        if args and args[0] in (target, name):
            args.pop(0)
        cmd = target + ''.join(' ' + ('\"${root}' + arg + '\"' if arg.startswith('/bat/') else shlex.quote(arg))
                               for arg in args)
        if any('|' in v or '\n' in v for v in (name, item['class'], cmd)):
            raise ValueError('unsafe manifest field')
        rows.append('|'.join([name, item['class'], str(int(item['timeout_s'])),
                              str(int(item['expect_exit'])), cmd]))
        for marker in item.get('expect_stdout', []):
            if marker.endswith('\n'):
                marker = marker[:-1]
            if '|' in marker or '\n' in marker or not marker:
                raise ValueError('invalid expected output marker: %s' % name)
            checks.append('|'.join((name, 'literal', marker, '')))
        for key, value in item.get('expect_json', {}).items():
            if not key.replace('_', '').isalnum() or str(value) not in ('>0', *map(str, range(256))):
                raise ValueError('invalid expected JSON counter: %s' % name)
            checks.append('|'.join((name, 'counter', key, str(value))))
    for item in document.get('companions', []) if isinstance(document, dict) else []:
        name, target = item['name'], item['path']
        if not name.replace('_', '').replace('-', '').isalnum() or target != '/bat/bin/' + name:
            raise ValueError('unsafe companion name/path')
        source = out / 'battery-bin/bin' / name
        if sha256(source) != item['sha256']:
            raise ValueError('companion checksum mismatch: %s' % name)
        dest = stage / target.lstrip('/')
        shutil.copyfile(source, dest)
        dest.chmod(0o755)
    (stage / 'bat/manifest.list').write_text('\n'.join(rows) + ('\n' if rows else ''))
    (stage / 'bat/manifest.checks').write_text('\n'.join(checks) + ('\n' if checks else ''))
    (stage / 'bat/manifest.sha256').write_text(
        sha256(manifest) + '\n' if manifest.is_file() else 'no-manifest\n')
    for p in [stage, *stage.rglob('*')]:
        os.utime(p, (EPOCH, EPOCH), follow_symlinks=False)
    return len(entries)

def stage_battery_diag(stage, out, cc, threads=False, mxcsr=False, case_c=False):
    """Append diagnostics without changing the original manifest or image."""
    for name in ('linux_signal_frame_diag', 'process_timer_abi_diag'):
        source = ROOT / 'fixtures/diag' / (name + '.S')
        dest = stage / 'bat/bin' / name
        need(['nice', '-n', '19', cc, '-static', '-nostdlib', '-no-pie',
              *(['-DMXP_OBSERVED_HEX=1'] if case_c and name == 'linux_signal_frame_diag' else []),
              '-Wl,-e,_start', '-Wl,-z,noexecstack', str(source), '-o', str(dest)],
             'compile ' + name)
        # GCC's temporary ccXXXXXX.o basename otherwise survives in .symtab.
        need(['strip', '--strip-all', str(dest)], 'strip ' + name)
        dest.chmod(0o755)
        with (stage / 'bat/manifest.list').open('a') as listing:
            listing.write('%s|fixture|25|0|/bat/bin/%s\n' % (name, name))
    if threads:
        name = 'kmod_threads_diag'
        dest = stage / 'bat/bin' / name
        need(['nice', '-n', '19', cc, '-std=gnu11', '-O2', '-static', '-pthread',
              '-fno-pie', '-no-pie', '-mavx2', '-Wall', '-Wextra',
              str(ROOT / 'fixtures/diag' / (name + '.c')), '-o', str(dest)],
             'compile ' + name)
        need(['strip', '--strip-all', str(dest)], 'strip ' + name)
        dest.chmod(0o755)
        with (stage / 'bat/manifest.list').open('a') as listing:
            listing.write('%s|fixture|25|0|/bat/bin/%s\n' % (name, name))
    if mxcsr:
        name = 'mxcsr_probe'
        dest = stage / 'bat/bin' / name
        need(['nice', '-n', '19', cc, '-std=gnu11', '-O1', '-static', '-pthread',
              '-mgeneral-regs-only', '-fno-pie', '-no-pie', '-Wall', '-Wextra',
              '-Wl,--build-id=none,-e,mxp_start', *(['-DMXP_CASE_C=1'] if case_c else []),
              str(ROOT / 'fixtures/diag/mxcsr_probe.c'), '-o', str(dest)], 'compile ' + name)
        need(['strip', '--strip-all', str(dest)], 'strip ' + name)
        dest.chmod(0o755)
        with (stage / 'bat/manifest.list').open('a') as listing:
            listing.write('%s|fixture|25|0|/bat/bin/%s\n' % (name, name))
        with (stage / 'bat/manifest.checks').open('a') as checks:
            checks.write('%s|literal|MXP: SUMMARY ok=%d bad=0|\n' % (name, 68 if case_c else 52))
    (stage / 'bat/manifest.sha256').write_text(
        sha256(stage / 'bat/manifest.list') + '\n')
    for p in [stage, *stage.rglob('*')]:
        os.utime(p, (EPOCH, EPOCH), follow_symlinks=False)



def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    ap.add_argument('--init', choices=('init', 'faults', 'spawn', 'battery'), default='init', help='which ELF becomes /sbin/init')
    ap.add_argument('--battery-diag', action='store_true',
                    help='append diagnostic signal/timer cases (requires --init battery)')
    ap.add_argument('--battery-diag2', action='store_true',
                    help='append signal, timer and thread diagnostics (requires --init battery)')
    ap.add_argument('--battery-diag3', action='store_true',
                    help='append signal, timer, thread and MXCSR diagnostics (requires --init battery)')
    ap.add_argument('--battery-diag4', action='store_true',
                    help='diag3 plus raw signal-path C1-C4 probes and observed signal MXCSR hex')
    ap.add_argument('--size-mib', type=int, default=None)
    ap.add_argument('--out', default=str(ROOT / 'build/ps5core-p3'))
    ap.add_argument('--image', help='image file name inside --out (default root.img, root-faults.img or root-spawn.img)')
    ap.add_argument('--cc', default=os.environ.get('CC', 'gcc'))
    ap.add_argument('-v', '--verbose', action='store_true', help='print the e2fsck and debugfs output')
    a = ap.parse_args()
    variants = (a.battery_diag, a.battery_diag2, a.battery_diag3, a.battery_diag4)
    if any(variants) and a.init != 'battery':
        ap.error('diagnostic variants require --init battery')
    if sum(variants) > 1:
        ap.error('choose only one diagnostic image variant')
    if a.size_mib is None:
        a.size_mib = 192 if a.init == 'battery' else 16
    if a.size_mib < (192 if a.init == 'battery' else 8):
        sys.exit('--size-mib must be >= %d' % (192 if a.init == 'battery' else 8))
    out = Path(a.out)
    out.mkdir(parents=True, exist_ok=True)
    elfs = build_elfs(out, a.cc, a.init == 'spawn') if a.init != 'battery' else {}
    stage = out / ('stage-battery-diag4' if a.battery_diag4 else
                   'stage-battery-diag3' if a.battery_diag3 else
                   'stage-battery-diag2' if a.battery_diag2 else
                   'stage-battery-diag' if a.battery_diag else 'stage-' + a.init)
    if a.init == 'battery':
        if stage.exists():
            shutil.rmtree(stage)
        ntests = stage_battery(stage, out, a.cc)
        if any(variants):
            stage_battery_diag(stage, out, a.cc,
                               threads=a.battery_diag2 or a.battery_diag3 or a.battery_diag4,
                               mxcsr=a.battery_diag3 or a.battery_diag4, case_c=a.battery_diag4)
            ntests += 4 if a.battery_diag3 or a.battery_diag4 else 3 if a.battery_diag2 else 2
    else:
        stage_tree(stage, elfs['p3_spawn_init' if a.init == 'spawn' else 'p3_' + a.init], elfs.get('p3_hello') if a.init == 'spawn' else None)
    conf = out / 'mke2fs-p3.conf'
    conf.write_text(MKE2FS_CONF)
    img = out / (a.image or ('root-battery-diag4.img' if a.battery_diag4 else
                            'root-battery-diag3.img' if a.battery_diag3 else
                            'root-battery-diag2.img' if a.battery_diag2 else
                            'root-battery-diag.img' if a.battery_diag else
                            'root.img' if a.init == 'init' else 'root-' + a.init + '.img'))
    size = a.size_mib << 20
    build_image(img, stage, size, conf, build_faketime(out, a.cc), a.init == 'spawn', a.init == 'battery')
    fsck_out, ls_out = validate(img, os.path.getsize(img))
    if a.verbose:
        print(fsck_out)
        print(ls_out)
    for name, p in elfs.items():
        print('elf   %-10s size=%d sha256=%s' % (name, p.stat().st_size, sha256(p)))
    if a.init == 'battery':
        print('battery tests=%d (plus 12 built-in tests) busybox=%s' % (ntests, sha256(out / 'battery-deps/busybox')))
    print('image %s init=p3_%s size=%d sha256=%s' % (img, a.init, os.path.getsize(img), sha256(img)))


if __name__ == '__main__':
    main()
