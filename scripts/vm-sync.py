#!/usr/bin/env python3
"""Upload sources to the unprivileged build account in the disposable VM."""
import argparse
import os
from pathlib import Path
import shlex
import shutil
import subprocess
from importlib.util import spec_from_file_location, module_from_spec

ROOT = Path(__file__).resolve().parents[1]
spec = spec_from_file_location('vm_test', ROOT / 'scripts/test-in-vm.py')
vm_test = module_from_spec(spec)
spec.loader.exec_module(vm_test)
parser = argparse.ArgumentParser()
parser.add_argument('--lkl', action='store_true', help='upload pinned LKL tree as well')
parser.add_argument(
    '--freebsd',
    action='store_true',
    help='upload the whole pinned FreeBSD source tree, including .git',
)
args = parser.parse_args()

selected_vendor = []
if args.lkl:
    selected_vendor.append(('lkl', ROOT / 'vendor/lkl'))
if args.freebsd:
    selected_vendor.append(('freebsd-src', ROOT / 'vendor/freebsd-src'))
for name, source in selected_vendor:
    if not source.is_dir() or not (source / '.git').exists():
        parser.error(f'missing fetched vendor tree: {source}')


user = os.environ.get("VM_SYNC_USER", "builder")
vm_root = os.environ.get("LKL_VM_ROOT", "/home/builder/lkl-freebsd")

if shutil.which('rsync') is None:
    parser.error('rsync is required on the development host')
subprocess.run(
    vm_test.ssh_args(user) + ['test -x /usr/local/bin/rsync'],
    check=True,
)
destination = f'{user}@127.0.0.1:{vm_root}'
transport = shlex.join(vm_test.ssh_args(user)[:-1])
excluded = ['vm', 'artifacts', 'build', 'vendor', '.git', '__pycache__']
command = [
    'rsync', '--recursive', '--links', '--perms', '--checksum',
    '--itemize-changes', '--rsh', transport,
    '--rsync-path', '/usr/local/bin/rsync',
]
# Deliberately omit --times: changed files get receiver-local timestamps.
# Checksum comparison leaves byte-identical files and their timestamps alone.
# Never --delete: remote build products and user files are not sync-owned.
subprocess.run(
    command + [f'--exclude=/{name}/' for name in excluded]
    + ['--exclude=__pycache__/', str(ROOT) + '/', destination + '/'],
    check=True,
)
for name, source in selected_vendor:
    subprocess.run(
        vm_test.ssh_args(user)
        + [f'mkdir -p {shlex.quote(vm_root + "/vendor/" + name)}'],
        check=True,
    )
    subprocess.run(
        command + [str(source) + '/', destination + f'/vendor/{name}/'],
        check=True,
    )

# Repair only future-dated source files left by the former tar transport.
# Build outputs, VM state and unrelated vendor trees are never traversed.
repair = '''
import os, stat, time
root = {vm_root!r}
excluded = {"vm", "artifacts", "build", "vendor", ".git", "__pycache__"}
roots = [root] + [root + "/vendor/" + name for name in {vendors!r}]
now = time.time_ns()
count = 0
for source_root in roots:
    for directory, directories, files in os.walk(source_root):
        directories[:] = [name for name in directories if name not in excluded]
        for name in files:
            path = os.path.join(directory, name)
            info = os.lstat(path)
            if stat.S_ISREG(info.st_mode) and info.st_mtime_ns > now:
                os.utime(path, ns=(info.st_atime_ns, now))
                count += 1
print("future source timestamps repaired:", count)
'''.replace('{vendors!r}', repr([name for name, _ in selected_vendor])).replace(
    '{vm_root!r}', repr(vm_root))
subprocess.run(
    vm_test.ssh_args(user)
    + [
        'if command -v python3 >/dev/null 2>&1; then '
        + 'python3 -c '
        + shlex.quote(repair)
        + '; else echo "python3 unavailable; future timestamp repair skipped"; fi'
    ],
    check=True,
)
