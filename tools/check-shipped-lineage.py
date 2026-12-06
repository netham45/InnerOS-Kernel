#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Fail a test bundle when its source drops fixes shipped through K71/F66/L142.

Run against committed source revisions, not a dirty checkout. Exact GPU blob
comparisons deliberately fail closed if a future GPU edit needs a new review.
Advance the published baselines and checks after the next release train.
"""

import argparse
from pathlib import Path
import re
import subprocess
import sys
import tempfile


KERNEL_SOURCE_BASES = {
    'v0.1.62': 'f3865920a',
    'v0.1.63': '62bc541a9',
    'v0.1.64': '7ce6c3a7b',
    'v0.1.65': '0114b5af5',
    'v0.1.66': '96311e9f8',
    'v0.1.67': 'd4ddc5afc',
}
GPU_FILES = (
    'core/dev/dev_gpu.c',
    'core/dev/dev_gpu.h',
    'core/dev/dev_gpu_vtest.c',
    'core/dev/lkl_dev.h',
    'tests/core_gpu_host_scanout.inc',
)
FRONTEND_PRODUCT = (
    'v0.1.60',  # The pre-61 product, including the private-BO recovery.
    '706b6ec3bfd7569245595d7dfff0957da692ca1a',  # Long striped recipes.
    '88032adb0a0588d667eca43b6e148aa8d14658a0',  # Bounded recipe streaming.
    'b8b786a2996a838bf71be0dfcda4169f48f10924',  # Venus teardown isolation.
)
SIGPIPE_ORIGINAL = '78a673028e15e36cbc2f762dea5f2af4fd26e231'
SIGPIPE_PORT = '3f3c9824bf627ff6687aee710d41e4622b375cfa'


def git(repo, *args, input=None):
    return subprocess.run(['git', '-C', str(repo), *args], input=input,
                          stdout=subprocess.PIPE, stderr=subprocess.PIPE, check=True).stdout


def blob(repo, ref, path, errors):
    try:
        return git(repo, 'show', f'{ref}:{path}')
    except subprocess.CalledProcessError:
        errors.append(f'{ref}: missing {path}')
        return b''


def contains(repo, ref, path, pattern, errors):
    if not re.search(pattern, blob(repo, ref, path, errors), re.MULTILINE):
        errors.append(f'{ref}: missing shipped {pattern.decode()} in {path}')


def ancestor(repo, earlier, later):
    return subprocess.run(['git', '-C', str(repo), 'merge-base', '--is-ancestor',
                           earlier, later], stdout=subprocess.DEVNULL,
                          stderr=subprocess.DEVNULL).returncode == 0


def clone_with_source(published, source, ref, destination):
    published = Path(published).resolve(strict=True)
    source = Path(source).resolve(strict=True)
    commit = git(source, 'rev-parse', '--verify', f'{ref}^{{commit}}').strip().decode()
    subprocess.run(['git', 'clone', '--quiet', '--shared', '--no-checkout',
                    str(published), str(destination)], check=True)
    git(destination, 'fetch', '--quiet', '--no-tags', str(source), commit)
    return commit


def check_kernel(repo, ref, errors):
    for tag, source_commit in KERNEL_SOURCE_BASES.items():
        if not ancestor(repo, source_commit, ref):
            errors.append(f'Kernel {tag}: source commit {source_commit} not in {ref}')

    # v68: a full 32-page swap write may exceed the virtqueue descriptor limit.
    contains(repo, ref, 'core/dev/dev_internal.h', rb'#define\s+DEV_BLK_SWAP_WB_MAXREQ\s+\(128u\s*<<\s*10\)', errors)
    contains(repo, ref, 'core/dev/dev_internal.h', rb'void\s+dev_virtio_req_read\s*\(', errors)
    contains(repo, ref, 'core/dev/dev_blk.c', rb'swap_cache\s*\?\s*write_bytes\s*<=\s*DEV_BLK_SWAP_WB_MAXREQ', errors)
    contains(repo, ref, 'core/dev/dev_blk.c', rb'dev_virtio_req_read\s*\(', errors)
    contains(repo, ref, 'core/dev/dev_virtio.c', rb'void\s+dev_virtio_req_read\s*\(', errors)
    contains(repo, ref, 'core/dev/test/dev_blk_host.c', rb'void\s+t_swap_cluster_write_back\s*\(', errors)
    # The old claim-wait fixture was superseded by recolouring and shared-growth gates.
    quartet = blob(repo, ref, 'scripts/core-quartet.py', errors)
    if not (b'q-dirty-rehome-lru-exercised' in quartet or
            (b'q-dirty-rehome-migration-exercised' in quartet and
             b'q-shared-growth-no-recolour' in quartet)):
        errors.append(f'{ref}: missing v68 dirty-rehome or successor quartet gate')

    # v69: both Wine paths shipped enabled, not merely compiled in.
    contains(repo, ref, 'kernel/arch/lkl/kernel/ext_user/ldt.c',
             rb'bool\s+lkl_wine_patch\s+__read_mostly\s*=\s*true\s*;', errors)
    contains(repo, ref, 'kernel/arch/lkl/kernel/ext_user/vdso.c',
             rb'static\s+bool\s+lkl_vdso32_syscall_requested\s*=\s*true\s*;', errors)
    for path in ('kernel/arch/lkl/kernel/ext_user/ia32_signal.c',
                 'fixtures/ia32_process.c', 'fixtures/ia32.sh'):
        if blob(repo, ref, path, errors) != blob(repo, 'v0.1.69', path, errors):
            errors.append(f'{ref}: {path} differs from shipped v69 i386 signal fixture')

    # v70/v71: these blobs contain the 40-context cap, shader/fence isolation,
    # hardened delayed-renderer test, and independent trace/wire checkpoints.
    for path in GPU_FILES:
        if blob(repo, ref, path, errors) != blob(repo, 'v0.1.71', path, errors):
            errors.append(f'{ref}: {path} differs from shipped v71 GPU source; review any successor fix')
    for name in (b'test_blob_isolation', b'test_fixed_wait_checkpoints'):
        contains(repo, ref, 'tests/core_gpu_host_tests.inc', rb'void\s+' + name + rb'\s*\(', errors)
    contains(repo, ref, 'core/dev/lkl_dev.h', rb'#define\s+LKL_GPU_DEFAULT_CONTEXTS\s+40u\b', errors)


def check_frontend(repo, ref, errors, require_4k):
    for commit in FRONTEND_PRODUCT:
        if not ancestor(repo, commit, ref):
            errors.append(f'Frontend: shipped product {commit} not in {ref}')
    if not (ancestor(repo, SIGPIPE_ORIGINAL, ref) or ancestor(repo, SIGPIPE_PORT, ref)):
        errors.append(f'Frontend: v65 SIGPIPE patch {SIGPIPE_ORIGINAL} or identical port {SIGPIPE_PORT} absent')
    if require_4k:
        contains(repo, ref, 'compositor/src/backend/ps5/backend.c',
                 rb'sceVideoOutGetResolutionStatus', errors)


def check_launcher(repo, ref, errors):
    if not ancestor(repo, 'v0.1.142', ref):
        errors.append(f'Launcher: published v0.1.142 not in {ref}')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--kernel-published', required=True, help='local InnerOS-Kernel checkout with v62-v71 tags')
    parser.add_argument('--kernel-source', required=True, help='local checkout of committed candidate source')
    parser.add_argument('--kernel-ref', required=True)
    parser.add_argument('--frontend-published', help='local InnerOS-Frontend checkout with v60-v66 tags')
    parser.add_argument('--frontend-source', help='local checkout of committed candidate source')
    parser.add_argument('--frontend-ref')
    parser.add_argument('--launcher-published', help='local InnerOS-Launcher checkout with v142 tag')
    parser.add_argument('--launcher-source', help='local checkout of committed candidate source')
    parser.add_argument('--launcher-ref')
    parser.add_argument('--require-4k', action='store_true', help='require the mainline 4K compositor product')
    args = parser.parse_args()
    frontend = (args.frontend_published, args.frontend_source, args.frontend_ref)
    launcher = (args.launcher_published, args.launcher_source, args.launcher_ref)
    if any(frontend + launcher) and not all(frontend + launcher):
        parser.error('a bundle must provide all Frontend and Launcher published/source/ref arguments')
    if args.require_4k and not all(frontend):
        parser.error('--require-4k needs a complete bundle')
    errors = []
    try:
        with tempfile.TemporaryDirectory(prefix='inneros-shipped-lineage-') as scratch:
            root = Path(scratch)
            kernel_repo = root / 'kernel'
            kernel_ref = clone_with_source(args.kernel_published, args.kernel_source,
                                           args.kernel_ref, kernel_repo)
            check_kernel(kernel_repo, kernel_ref, errors)
            if all(frontend):
                frontend_repo = root / 'frontend'
                frontend_ref = clone_with_source(args.frontend_published, args.frontend_source,
                                                 args.frontend_ref, frontend_repo)
                check_frontend(frontend_repo, frontend_ref, errors, args.require_4k)
                launcher_repo = root / 'launcher'
                launcher_ref = clone_with_source(args.launcher_published, args.launcher_source,
                                                 args.launcher_ref, launcher_repo)
                check_launcher(launcher_repo, launcher_ref, errors)
    except (OSError, subprocess.CalledProcessError) as exc:
        print(f'Lineage check could not read committed refs: {exc}', file=sys.stderr)
        return 2
    for error in errors:
        print('MISSING ' + error, file=sys.stderr)
    if errors:
        print(f'Shipped lineage FAIL ({len(errors)} missing checks)', file=sys.stderr)
        return 1
    print('Shipped lineage PASS (Kernel v62-v71' +
          (', Frontend v60-v66, Launcher v142' if all(frontend) else '') + ')')
    return 0


if __name__ == '__main__':
    sys.exit(main())
