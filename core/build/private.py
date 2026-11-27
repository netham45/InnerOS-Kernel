#!/usr/bin/env python3
"""Build a private core from copied sources without freezing the live worktree."""
import argparse
import fcntl
import json
import os
from pathlib import Path
import re
import subprocess
import sys
from layout import ROOT
from provenance import PRIVATE_MARKER, canonical, sha256, snapshot_files
from publication import check_open
from includes import closure, controller_inputs, controller_roots

# Everything used by the blob build and its sealed controller/header bundle.
# The large upstream checkout is deliberately not copied: git archive uses its
# immutable pinned commit through the ordinary read-only source mount.
SCOPES = ('core', 'kernel', 'kmod', 'tools', 'include', 'config', 'Makefile', 'sources.lock.json')
# The loader's blob validator (host port): core/build/ps5_container.py checks every PS5 container against it.
PS5_VALIDATOR = 'ps5/loader_blob.py'


def git(*args):
    return subprocess.check_output(['git', '-C', str(ROOT), *args],
                                   env=dict(os.environ, GIT_OPTIONAL_LOCKS='0'))


def source_scopes(root):
    selected, _ = closure(root, controller_inputs(root), controller_roots(root))
    scopes = list(SCOPES)
    if (root / PS5_VALIDATOR).is_file():
        scopes.append(PS5_VALIDATOR)
    scopes.extend(str(path) for path in selected
                  if not any(path == Path(base) or Path(base) in path.parents for base in SCOPES))
    return scopes


def describe(root, scopes, run_git, original_root):
    """Marker record for copied `scopes` under `root`, diffed against `run_git`'s HEAD."""
    head = run_git('rev-parse', 'HEAD').decode('ascii').strip()
    object_format = run_git('rev-parse', '--show-object-format').decode('ascii').strip()
    baseline = {}
    for row in run_git('ls-tree', '-r', '-z', head, '--', *scopes).split(b'\0'):
        if not row:
            continue
        description, name = row.split(b'\t', 1)
        mode, kind, oid = description.decode('ascii').split()
        if kind != 'blob':
            raise ValueError('private source scope contains a gitlink: ' + os.fsdecode(name))
        baseline[os.fsdecode(name)] = (mode, oid)
    files = snapshot_files(root, scopes, object_format)
    changes = []
    for path in sorted(baseline.keys() | files.keys()):
        before, after = baseline.get(path), files.get(path)
        if after is not None and before == (after['mode'], after['git_blob']):
            continue
        changes.append(dict(path=path, change='added' if before is None else 'deleted' if after is None else 'modified',
                            head_mode=before[0] if before else None,
                            head_blob=before[1] if before else None,
                            copy_mode=after['mode'] if after else None,
                            copy_sha256=after['sha256'] if after else None))
    return dict(format_version=1, original_root=str(original_root), git_head=head,
                object_format=object_format, scopes=scopes, changes=changes,
                snapshot_sha256=sha256(canonical(files)))


def snapshot(destination):
    scopes = source_scopes(ROOT)
    marker = destination / PRIVATE_MARKER
    if destination.exists():
        if not marker.is_file() or json.loads(marker.read_text()).get('original_root') != str(ROOT):
            raise ValueError('refusing to overwrite a directory not owned by this private builder: ' + str(destination))
        previous = json.loads(marker.read_text())
        for scope in previous['scopes']:
            if scope not in scopes and not any(scope.startswith(base + '/') for base in scopes):
                stale = destination / scope
                if stale.is_file():
                    stale.unlink()             # An obsolete exact-file scope from our prior snapshot.
    destination.mkdir(parents=True, exist_ok=True)
    for scope in scopes:
        source, target = ROOT / scope, destination / scope
        if source.is_dir():
            target.mkdir(parents=True, exist_ok=True)
            subprocess.run(['rsync', '-aL', '--delete', '--exclude=__pycache__/',
                            '--exclude=.git/', str(source) + '/', str(target) + '/'], check=True)
        else:
            target.parent.mkdir(parents=True, exist_ok=True)
            subprocess.run(['rsync', '-aL', str(source), str(target)], check=True)
    record = describe(destination, scopes, git, ROOT)
    temporary = marker.with_name(marker.name + '.new')
    temporary.write_text(json.dumps(record, sort_keys=True, indent=2) + '\n')
    temporary.replace(marker)
    return record


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--name', required=True)
    parser.add_argument('--both', action='store_true')
    parser.add_argument('--containers', action='store_true', help='container kernel config (make CORE_CONTAINERS=1)')
    parser.add_argument('--core-test', choices=('0', '1', '2'), default='0')
    parser.add_argument('--target', choices=('freebsd', 'ps5'), default='freebsd', help='make LKL_TARGET')
    parser.add_argument('--ps5-stages', choices=('0', '1', '2'), default='0', help='PS5 only: 0 = M1 hello shims, 1 = M2a (through INIT), 2 = M3 (adds BOOT+HALT)')
    parser.add_argument('--quartet-shim', choices=('0', '1'), default='0', help='TEST-ONLY FreeBSD-target blob with the quartet-invariant shim projector over the 4 KiB pmap (make CORE_QUARTET_SHIM=1; builds the quartet kernel)')
    parser.add_argument('--balloon', choices=('0', '1'), default='0', help='FreeBSD-target test blob with the virtio-balloon device + LKL_CTL_BALLOON (make CORE_BALLOON=1; the PS5 target has it by default; docs/PS5_GPU_BALLOON.md)')
    parser.add_argument('--thp', choices=('0', '1'), default='0', help='opt-in quartet kernel THP + core 2 MiB leaf capability (make CORE_THP=1)')
    parser.add_argument('--source', default='vendor/lkl')
    parser.add_argument('--jobs', default='2')
    parser.add_argument('--cc', default='gcc')
    parser.add_argument('--ld', default='ld')
    parser.add_argument('--objcopy', default='objcopy')
    parser.add_argument('--objdump', default='objdump')
    parser.add_argument('--image', default='localhost/lklfb-ps5-build:latest')
    parser.add_argument('--kcflags', default=os.environ.get('KCFLAGS', ''))
    parser.add_argument('--cache', type=Path, default=Path.home() / '.cache/lkl-core/kernel-v1')
    parser.add_argument('--cache-gb', default='12')
    args = parser.parse_args()
    if not re.fullmatch(r'[A-Za-z0-9][A-Za-z0-9_.-]{0,63}', args.name) or args.name in ('core', 'core-test'):
        parser.error('PRIVATE must be a simple name (max 64 bytes), not core/core-test')
    if args.thp == '1' and not (args.quartet_shim == '1' or args.target == 'ps5'):
        parser.error('--thp 1 needs --quartet-shim 1 or --target ps5')
    if (ROOT / PRIVATE_MARKER).exists():
        parser.error('create private snapshots from the live repository, not from an existing source copy')
    base = ROOT / 'build' / args.name
    if not base.resolve().is_relative_to(ROOT):
        parser.error('private build path escapes the worktree')
    try:
        for directory in (base, base / 'core', base / 'core-test'):
            check_open(directory)
    except ValueError as error:
        parser.error(str(error))
    base.mkdir(parents=True, exist_ok=True)
    with (base / '.private-build.lock').open('a') as lock:
        try:
            fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
        except BlockingIOError:
            parser.error('this PRIVATE name is already building; use your own name')
        source = Path(args.source).expanduser()
        source = source.resolve() if source.is_absolute() else (ROOT / source).resolve()
        if not source.is_dir() and args.source == 'vendor/lkl':
            source = Path.home() / 'lkl-freebsd/vendor/lkl'
        if not source.is_dir():
            parser.error('missing pinned upstream checkout; set CORE_LKL_SOURCE')
        destination = base / 'src'
        record = snapshot(destination)
        print(json.dumps(dict(kind='private_core_snapshot', name=args.name,
                              source_root=str(destination), git_head=record['git_head'],
                              snapshot_sha256=record['snapshot_sha256'], changes=len(record['changes']))), flush=True)
        make = 'gmake' if sys.platform.startswith('freebsd') else 'make'
        command = [make, 'core-blobs' if args.both else 'core-blob', 'PRIVATE=',
                   'CORE_LKL_SOURCE=' + str(source), 'CORE_JOBS=' + args.jobs,
                   'CORE_CC=' + args.cc, 'CORE_LD=' + args.ld,
                   'CORE_OBJCOPY=' + args.objcopy, 'CORE_OBJDUMP=' + args.objdump,
                   'CORE_CONTAINER_IMAGE=' + args.image, 'LKL_CORE_TEST=' + args.core_test,
                   'CORE_CONTAINERS=' + ('1' if args.containers else '0'),
                   'LKL_TARGET=' + args.target, 'PS5_CORE_STAGES=' + args.ps5_stages,
                   'CORE_QUARTET_SHIM=' + args.quartet_shim, 'CORE_THP=' + args.thp, 'CORE_BALLOON=' + args.balloon]
        command.extend(('CORE_KERNEL_BUILD=build/core', 'KCFLAGS=' + args.kcflags,
                        'CORE_KERNEL_CACHE=' + str(args.cache.expanduser().resolve()),
                        'CORE_KERNEL_CACHE_GB=' + args.cache_gb))
        if not args.both:
            command.append('CORE_BUILD=build/' + ('core-test' if args.core_test == '1' else 'core'))
        environment = os.environ.copy()
        for variable in ('MAKEFLAGS', 'MFLAGS', 'MAKEOVERRIDES', 'CORE_BUILD', 'CORE_KERNEL_BUILD', 'PRIVATE'):
            environment.pop(variable, None)
        result = subprocess.run(command, cwd=destination, env=environment, check=False)
        directories = ('core', 'core-test') if args.both else ('core-test' if args.core_test == '1' else 'core',)
        exports = []
        if result.returncode == 0:
            for directory in directories:
                output = base / directory if args.both else base
                check_open(output)
                output.mkdir(parents=True, exist_ok=True)
                built = destination / 'build' / directory
                subprocess.run(['rsync', '-a', str(built / 'lkl-core.bin'),
                                str(built / 'lkl-core.elf'), str(output) + '/'], check=True)
                subprocess.run(['rsync', '-a', '--delete', str(built / 'bundle') + '/',
                                str(output / 'bundle') + '/'], check=True)
                exports.append(str(output / 'lkl-core.bin'))
                if args.target == 'ps5':
                    subprocess.run(['rsync', '-a', str(built / 'lkl-core-ps5.blob'), str(output) + '/'], check=True)
                    exports.append(str(output / 'lkl-core-ps5.blob'))
        print(json.dumps(dict(kind='private_core_build', name=args.name, exit_status=result.returncode,
                              blobs=exports)), flush=True)
        return result.returncode


if __name__ == '__main__':
    sys.exit(main())
