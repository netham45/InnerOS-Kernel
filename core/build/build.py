#!/usr/bin/env python3
"""Use a complete native toolchain, or the established Linux build container.

The upstream repository is read only (git archive of kernel/.upstream). Blob
outputs stay in the worktree; content-addressed kernel builds are shared.
"""
import argparse
import os
from pathlib import Path
import secrets
import shutil
import subprocess
import sys
from publication import build_lock, check_open

ROOT = Path(__file__).resolve().parents[2]

CONTAINER_TIMEOUT_SECONDS = 7200


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--target', choices=('core-blob-native', 'core-kernel-native'), required=True)
    p.add_argument('--build', required=True)
    p.add_argument('--kernel-build', required=True)
    p.add_argument('--source', default='vendor/lkl')
    p.add_argument('--jobs', default='2')
    p.add_argument('--cc', default='gcc')
    p.add_argument('--ld', default='ld')
    p.add_argument('--objcopy', default='objcopy')
    p.add_argument('--objdump', default='objdump')
    p.add_argument('--core-test', choices=('0', '1', '2'), default='0')
    p.add_argument('--image', default='localhost/lklfb-ps5-build:latest')
    p.add_argument('--kcflags', default=os.environ.get('KCFLAGS', ''))
    p.add_argument('--version', default='')
    p.add_argument('--lkl-target', choices=('freebsd', 'ps5'), default='freebsd', help='make LKL_TARGET (core/include/lkl_target.h)')
    p.add_argument('--ps5-stages', choices=('1', '2'), default='2', help='PS5 only: 1 = through INIT, 2 = release build through BOOT/HALT')
    p.add_argument('--ps5-extra-cflags', default='', help='PS5 host verification builds only (make PS5_EXTRA_CFLAGS)')
    p.add_argument('--containers', action='store_true', help='container kernel config (make CORE_CONTAINERS=1)')
    p.add_argument('--ps5-kernel', choices=('0', '1'), default='0', help='PS5 kernel fragment config/lkl-ps5.config (make CORE_PS5_KERNEL; implied by --lkl-target ps5)')
    p.add_argument('--thp', choices=('0', '1'), default='0', help='opt-in PS5 guest THP: kernel fragment config/lkl-ps5-thp.config + core -DLKL_PS5_MAP2M (make CORE_THP; default 0)')
    p.add_argument('--smp', choices=('0', '1'), default='0', help='SMP kernel and core (make CORE_SMP=1)')
    p.add_argument('--diag', choices=('0', '1'), default='0', help='PS5 hung-task diagnostics (make CORE_DIAG=1)')
    p.add_argument('--usbip', choices=('0', '1'), default='0', help='host USB devices over USB/IP (make CORE_USBIP=1)')
    p.add_argument('--profile', choices=('profiled', 'release'), default='profiled', help='release: no recorders, traces or counters (make INNEROS_PROFILE)')
    p.add_argument('--cache', type=Path, default=Path.home() / '.cache/lkl-core/kernel-v1')
    p.add_argument('--cache-gb', default='12')
    args = p.parse_args()
    try:
        check_open(Path(args.build), args.version)
        check_open(Path(args.kernel_build))
    except ValueError as error:
        p.error(str(error))
    source = Path(args.source).expanduser()
    source = source.resolve() if source.is_absolute() else (ROOT / source).resolve()
    if not source.is_dir() and args.source == 'vendor/lkl':
        # The integration worktree deliberately doesn't duplicate the upstream
        # checkout. This is the same archive source used by ps5/build-mn.sh.
        source = Path.home() / 'lkl-freebsd/vendor/lkl'
    if not source.is_dir():
        p.error('missing pinned source checkout; set CORE_LKL_SOURCE to the LKL git repository')
    cache = args.cache.expanduser().resolve()
    cache.mkdir(parents=True, exist_ok=True)
    make = 'gmake' if sys.platform.startswith('freebsd') else 'make'
    command = [make, args.target, 'CORE_BUILD=' + args.build,
               'CORE_KERNEL_BUILD=' + args.kernel_build,
               'CORE_LKL_SOURCE=' + str(source), 'CORE_JOBS=' + args.jobs,
               'CORE_CC=' + args.cc, 'CORE_LD=' + args.ld,
               'CORE_OBJCOPY=' + args.objcopy, 'CORE_OBJDUMP=' + args.objdump,
               'LKL_CORE_TEST=' + args.core_test, 'KCFLAGS=' + args.kcflags,
               'CORE_VERSION=' + args.version, 'CORE_KERNEL_CACHE=' + str(cache),
               'CORE_KERNEL_CACHE_GB=' + args.cache_gb,
               'CORE_CONTAINERS=' + ('1' if args.containers else '0'),
               'CORE_PS5_KERNEL=' + args.ps5_kernel,
               'CORE_THP=' + args.thp,
               'CORE_SMP=' + args.smp, 'CORE_DIAG=' + args.diag, 'CORE_USBIP=' + args.usbip, 'INNEROS_PROFILE=' + args.profile,
               'LKL_TARGET=' + args.lkl_target, 'PS5_CORE_STAGES=' + args.ps5_stages,
               'CORE_CFLAGS_EXTRA=' + os.environ.get('CORE_CFLAGS_EXTRA', ''),
               'PS5_EXTRA_CFLAGS=' + args.ps5_extra_cflags]
    required = [make, args.cc, args.ld, args.objcopy, args.objdump, 'as', 'ar', 'nm',
                'flex', 'bison', 'm4', 'bc', 'perl', 'git', 'depmod']
    container_name = None
    missing = [name for name in required if shutil.which(name) is None]
    if missing:
        if not shutil.which('podman'):
            p.error('missing toolchain commands: ' + ', '.join(missing) + '; install them or provide podman and ' + args.image)
        # Preserve absolute paths so incremental Kbuild outputs remain usable
        # both inside and outside the container. Upstream is a read-only mount.
        container_name = "lkl-core-" + secrets.token_hex(8)
        image_id = subprocess.check_output(
            ['podman', 'image', 'inspect', '--format', '{{.Id}}', args.image], text=True).strip()
        git_mount = []
        if not (ROOT / '.private-source.json').is_file():
            common = subprocess.check_output(
                ['git', '-C', str(ROOT), 'rev-parse', '--path-format=absolute', '--git-common-dir'], text=True).strip()
            git_mount = ['-v', common + ':' + common + ':ro']
        command = ['podman', 'run', '--rm', '--name', container_name,
                   '--timeout', str(CONTAINER_TIMEOUT_SECONDS), '--userns=keep-id',
                   '-v', str(ROOT) + ':' + str(ROOT),
                   '-v', str(source) + ':' + str(source) + ':ro',
                   '-v', str(cache) + ':' + str(cache),
                   *git_mount,
                   '-e', 'CORE_BUILD_IMAGE_ID=' + image_id,
                   '-e', 'CORE_BUILD_IMAGE_NAME=' + args.image,
                   '-e', 'GIT_OPTIONAL_LOCKS=0',
                   '-w', str(ROOT), image_id, *command]
        command = [sys.executable, str(ROOT / 'core/build/container_guard.py'),
                   '--parent-pid', str(os.getpid()), '--name', container_name,
                   '--timeout-seconds', str(CONTAINER_TIMEOUT_SECONDS), '--', *command]
    environment = os.environ.copy()
    # The wrapper launches an explicit inner make; don't inherit inaccessible
    # GNU jobserver descriptors from the outer process.
    environment.pop('MAKEFLAGS', None)
    environment.pop('MFLAGS', None)
    try:
        with build_lock(Path(args.build), args.version):
            return subprocess.run(command, cwd=ROOT, env=environment, check=False,
                                  start_new_session=container_name is not None).returncode
    except (ValueError, BlockingIOError) as error:
        p.error(str(error))


if __name__ == '__main__':
    sys.exit(main())
