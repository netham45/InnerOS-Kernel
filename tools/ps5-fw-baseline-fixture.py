#!/usr/bin/env python3
"""Write or validate the minimal frozen 10.60 source fixture."""
import argparse
import hashlib
import json
from pathlib import PurePosixPath
import subprocess
import sys

from ps5_fw_baseline import BASELINE, FIXTURE, ROOT, files, git_available, git_bytes, read_bytes

PATCHES = {'10-ack-channel', '40-core-mode', '92-sync-pmap-arg',
           '93-bootstrap-harden', '99zzzz-layout-reload'}


def selected(path):
    p = PurePosixPath(path)
    if path in ('core/host/host_thread.c', 'core/host/host_str.c',
                'core/entry/lkl_keep.h', 'core/mm/lkl_mm.h', 'core/vec/lkl_vec.h',
                'kernel/arch/lkl/include/uapi/asm/host_ops.h',
                'ps5/iface_module.c', 'ps5/iface/ps5_bindings.json'):
        return True
    if path.startswith('core/target/ps5/') and p.suffix in ('.c', '.h', '.inc', '.S'):
        return True
    if path.startswith(('core/include/', 'core/host/')) and p.suffix == '.h':
        return True  # Headers required to rebuild the pre-cutover filled-state reference.
    if path.startswith(('ps5/iface/families/', 'ps5/iface/runtime/')) and p.suffix == '.h':
        return True
    return path in {f'ps5/loader-patches/standalone-{name}.patch' for name in PATCHES}


def git_paths():
    output = subprocess.check_output(['git', 'ls-tree', '-r', '--name-only', BASELINE], cwd=ROOT)
    return tuple(path for path in output.decode().splitlines() if selected(path))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument('--write', action='store_true', help='generate fixture from pinned Git commit')
    mode.add_argument('--check', action='store_true', help='validate checksums and Git bytes if available')
    args = parser.parse_args()
    if args.write:
        if not git_available():
            raise ValueError(f'cannot generate fixture: Git commit {BASELINE} is unavailable')
        paths = git_paths()
        digests = {}
        for path in paths:
            content = git_bytes(path)
            dest = FIXTURE / path
            dest.parent.mkdir(parents=True, exist_ok=True)
            if not dest.exists() or dest.read_bytes() != content:
                dest.write_bytes(content)
            digests[path] = hashlib.sha256(content).hexdigest()
        (FIXTURE / 'MANIFEST.json').write_text(json.dumps({
            'source_commit': BASELINE, 'files': digests}, indent=2) + '\n')
    else:
        paths = files()
        if git_available() and paths != git_paths():
            raise ValueError('baseline fixture path list differs from pinned Git sources')
        for path in paths:
            read_bytes(path)
        actual = {p.relative_to(FIXTURE).as_posix() for p in FIXTURE.rglob('*') if p.is_file()}
        if actual != set(paths) | {'MANIFEST.json'}:
            raise ValueError(f'baseline fixture files differ from manifest: {sorted(actual ^ (set(paths) | {"MANIFEST.json"}))}')
    print(f'baseline fixture: {len(paths)} files')
    return 0


if __name__ == '__main__':
    try:
        sys.exit(main())
    except (OSError, ValueError, subprocess.CalledProcessError) as exc:
        print(f'ps5-fw-baseline-fixture: {exc}', file=sys.stderr)
        sys.exit(1)
