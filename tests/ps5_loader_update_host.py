#!/usr/bin/env python3
"""Updating InnerOS after Linux has run always launches: every released kernel of tests/ps5_released_kernels.json, then the current loader and core, on the simulated PS5 kernel of
tests/ps5_loader_launch_host.c (scenarios: tests/ps5_loader_update_host.c).

Each release's loader is built from its own patch chain with its own firmware registry and table format, and gives its own table to a core of its own ID set and ABI version.  Those files are read
from git by the blob names recorded in the JSON, so a checkout needs its history.

  ps5_loader_update_host.py [stride]      a loader is killed at every stride-th marker (default 11)"""
import json
from pathlib import Path
import re
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'ps5'))
sys.path.insert(0, str(ROOT / 'tests'))
import build_module_loader as bml  # noqa: E402
import loader_blob  # noqa: E402
import ps5_loader_launch_host as launch  # noqa: E402

RELEASED = json.loads((ROOT / 'tests/ps5_released_kernels.json').read_text())
# what the old loader shares by name with the new one and the scenarios must still reach
OLD_NAMES = ('g_loader_fw_table', 'kdset_dmap_1060', 'fw1060_profile_bind', 'loader_fw_table_open')


def git(*args):
    return subprocess.run(['git', '-C', str(ROOT), *args], check=True, capture_output=True).stdout


def check_recorded():
    """A release whose commit this clone has must hold exactly the recorded files."""
    for name, release in RELEASED['releases'].items():
        if subprocess.run(['git', '-C', str(ROOT), 'cat-file', '-e', release['commit'] + '^{commit}'], capture_output=True).returncode:
            continue
        files = RELEASED['inputs'][release['inputs']]
        found = git('rev-parse', *(f'{release["commit"]}:{path}' for path in files)).decode().split()
        if found != list(files.values()):
            raise SystemExit(f'{name}: tests/ps5_released_kernels.json does not match its commit')


def abi_of(header):
    return int(re.search(r'^#define LKL_CORE_ABI_VERSION\s+(\d+)', header, re.M).group(1))


def core(name, code_bytes, style, ids, abi, tag):
    """launch.core(), with the release's ABI version in the image and its table's tag in the container."""
    out = launch.core(name, code_bytes, style, ids)
    header = list(loader_blob.HEADER.unpack_from(out))
    header[7] = tag
    header[-1] = bytes(32)
    loader_blob.HEADER.pack_into(out, 0, *header)
    out[0x1000 + 8:0x1000 + 12] = abi.to_bytes(4, 'little')
    out[96:128] = loader_blob.blob_digest(out)
    return out


def golden(tree, path):
    """The release's own 10.60 table: its registry, checked against its ID header."""
    launch.run(sys.executable, tree / 'tools/ps5-fw-table-gen.py', '--check', '--golden-table', path)
    return path.read_bytes()


def table_tag(table):
    return int.from_bytes(table[16:24], 'little') ^ (int.from_bytes(table[8:12], 'little') << 56)


def old_loader(tmp, inputs):
    """The loader of the releases that share `inputs`, as one object that keeps only what the scenarios call."""
    tree = tmp / f'tree-{inputs}'
    for path, blob in RELEASED['inputs'][inputs].items():
        (tree / path).parent.mkdir(parents=True, exist_ok=True)
        (tree / path).write_bytes(git('cat-file', 'blob', blob))
    recipe = json.loads((tree / 'ps5/release/loader.json').read_text())
    saved = bml.ROOT, bml.PATCHES, launch.RELEASE
    bml.ROOT, bml.PATCHES, launch.RELEASE = tree, tree / 'ps5/loader-patches', recipe
    try:
        _, parts, main_o = launch.build_side(tmp, f'old-{inputs}', recipe['patches'], 'old_loader_main', launch.SOURCES)
    finally:
        bml.ROOT, bml.PATCHES, launch.RELEASE = saved
    merged = tmp / f'old-{inputs}-merged.o'
    launch.run('ld', '-r', *parts, main_o, '-o', merged)
    rename = [f'--redefine-sym={n}=old_{n}' for n in OLD_NAMES]
    keep = [f'--keep-global-symbol={n}' for n in ('old_loader_main', *(f'old_{n}' for n in OLD_NAMES))]
    launch.run('objcopy', *rename, merged)
    launch.run('objcopy', *keep, merged)
    return tree, merged


def main():
    stride = sys.argv[1] if len(sys.argv) > 1 else '11'
    check_recorded()
    (ROOT / 'build').mkdir(exist_ok=True)
    with tempfile.TemporaryDirectory(prefix='loader-update-', dir=ROOT / 'build') as name:
        tmp = Path(name)
        new_table = golden(ROOT, tmp / 'golden.bin')
        new_abi = abi_of((ROOT / 'core/include/lkl_core_abi.h').read_text())
        (tmp / 'new.blob').write_bytes(core('new', 0x5000, 1, new_table[16:48], new_abi, table_tag(new_table)))
        flags, parts, main_o = launch.build_side(tmp, 'new', launch.RELEASE['patches'], 'loader_main', launch.SOURCES)
        launch.run('objcopy', '--keep-global-symbol=loader_main', main_o)
        binaries, failed = {}, []
        for release, facts in RELEASED['releases'].items():
            inputs = facts['inputs']
            if inputs not in binaries:
                tree, old = old_loader(tmp, inputs)
                table = golden(tree, tmp / f'golden-{inputs}.bin')
                binary = tmp / f'update-{inputs}'
                launch.run('cc', *flags, '-Wextra', '-Wno-unused-function', ROOT / 'tests/ps5_loader_update_host.c', *parts, main_o, old, '-no-pie', '-o', binary)
                binaries[inputs] = binary, tree, table
            binary, tree, table = binaries[inputs]
            abi = abi_of((tree / 'core/include/lkl_core_abi.h').read_text())
            if abi != facts['abi']:
                raise SystemExit(f'{release}: recorded ABI {facts["abi"]}, its header says {abi}')
            (tmp / 'old.blob').write_bytes(core('old', 0x3000, 0, table[16:48], abi, table_tag(table)))
            print(f'#### {release} ({facts["commit"][:10]}): ABI {abi}, table ID set {table[16:22].hex()}; current: ABI {new_abi}, ID set {new_table[16:22].hex()}', flush=True)
            if subprocess.run([str(binary), str(tmp / 'golden.bin'), str(tmp / f'golden-{inputs}.bin'), str(new_abi), stride]).returncode:
                failed.append(release)
        if failed:
            raise SystemExit(f'loader-update-host: FAIL: {" ".join(failed)}')
        print(f'loader-update-host: PASS ({len(RELEASED["releases"])} releases)')


if __name__ == '__main__':
    main()
