#!/usr/bin/env python3
"""Stage the core release assets using the headers frozen by the blob packer."""
import gzip
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tarfile
import tempfile

ROOT = Path(__file__).resolve().parents[2]
HEADERS = ('lkl_core_abi.h', 'lkl_bridge_abi.h')


def digest(path):
    with path.open('rb') as stream:
        return hashlib.file_digest(stream, 'sha256').hexdigest()


def bridge_args_size(include):
    source = '''#include <stdio.h>
#include "lkl_bridge_abi.h"
int main(void) { printf("%zu\\n", sizeof(struct lkl_ctl_bridge_args)); }
'''
    with tempfile.TemporaryDirectory() as temporary:
        binary = Path(temporary) / 'abi-size'
        subprocess.run(['cc', '-std=c11', '-I', str(include), '-x', 'c', '-', '-o', str(binary)],
                       input=source, text=True, check=True)
        return int(subprocess.check_output([binary]))


def write_json(path, value):
    path.write_text(json.dumps(value, indent=2, sort_keys=True) + '\n', encoding='utf-8')


def stage(build, output):
    bundle = build / 'bundle'
    provenance = json.loads((bundle / 'manifest.json').read_text())
    include = bundle / 'core/include'
    headers = {name: provenance['files']['core/include/' + name] for name in HEADERS}
    for name, expected in headers.items():
        if digest(include / name) != expected:
            raise ValueError(f'{include / name} does not match the frozen bundle manifest')

    output.mkdir()
    blob = output / 'lkl-core-ps5.blob'
    seal = output / 'abi-seal.json'
    archive = output / 'core-abi-headers.tar.gz'
    shutil.copyfile(build / blob.name, blob)
    write_json(seal, {
        'blob': blob.name,
        'blob_sha256': digest(blob),
        'headers': headers,
        'headers_dir': 'include',
        'sizeof_lkl_ctl_bridge_args': bridge_args_size(include),
    })
    with archive.open('wb') as compressed, gzip.GzipFile(filename='', fileobj=compressed, mode='wb', mtime=0) as stream:
        with tarfile.open(fileobj=stream, mode='w') as tar:
            for name in HEADERS:
                header = include / name
                member = tarfile.TarInfo('include/' + name)
                member.size = header.stat().st_size
                with header.open('rb') as data:
                    tar.addfile(member, data)

    write_json(output / 'core.manifest.json', {
        'repo': os.environ['GITHUB_REPOSITORY'],
        'commit': provenance['source']['git_head'],
        'profile': 'release' if '-DLKL_PROFILING=0' in provenance['core_cflags'].split() else 'profiled',
        'features': ['disk_stripe_v1', 'disk_stripe_v2'],   # v2: stripe sets may have the part count of the 2 GiB layout (lkl_boot_stripe_parts_ok)
        'files': [{'name': path.name, 'size': path.stat().st_size} for path in (blob, seal, archive)],
        'build_inputs': {
            'lkl_upstream': provenance['source']['lkl_upstream'],
            'environment': json.loads((ROOT / 'ps5/env/env.lock.json').read_text()),
            'core_cflags': provenance['core_cflags'],
            'lkl_core_test': provenance['lkl_core_test'],
            'kcflags': provenance['lkl_kcflags'],
            'toolchain': provenance['toolchain'],
        },
    })


if __name__ == '__main__':
    if len(sys.argv) != 3:
        raise SystemExit(f'usage: {sys.argv[0]} BUILD_DIR RELEASE_DIR')
    stage(*map(Path, sys.argv[1:]))
