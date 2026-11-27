#!/usr/bin/env python3
"""Protect versioned blob outputs once a successful pack has published them."""
import argparse
from contextlib import contextmanager
import fcntl
import hashlib
import json
from pathlib import Path
import re

MARKER = '.published.json'


def validate_version(version):
    if not re.fullmatch(r'[A-Za-z0-9][A-Za-z0-9_.-]{0,63}', version):
        raise ValueError('CORE_VERSION must be a simple release name (max 64 bytes)')


def check_open(directory, version=''):
    directory = Path(directory)
    if version:
        validate_version(version)
        if directory.name not in ('core-' + version, 'core-' + version + '-test'):
            raise ValueError('versioned outputs must use build/core-' + version + '[-test]')
    if (directory / MARKER).exists():
        raise ValueError(str(directory) + ' is published and immutable; choose a new CORE_VERSION')
    if version and (directory / 'lkl-core.bin').exists():
        raise ValueError(str(directory) + ' already contains this version; seal it or choose a new CORE_VERSION')


@contextmanager
def build_lock(directory, version=''):
    """Serialize public builds of one version, including container builds."""
    directory = Path(directory)
    check_open(directory, version)
    if not version:
        yield
        return
    directory.mkdir(parents=True, exist_ok=True)
    with (directory / '.release-build.lock').open('a') as stream:
        try:
            fcntl.flock(stream, fcntl.LOCK_EX | fcntl.LOCK_NB)
        except BlockingIOError:
            raise BlockingIOError(str(directory) + ' is already building') from None
        check_open(directory, version)
        yield


def seal(directory, version):
    """Seal a completed pair member, or protect a pre-existing legacy release."""
    validate_version(version)
    directory = Path(directory)
    check_open(directory)
    manifest = json.loads((directory / 'bundle/manifest.json').read_text())
    if manifest.get('published_version', version) != version:
        raise ValueError('requested version differs from the packed manifest')
    hashes = {}
    for name, key in (('lkl-core.bin', 'blob_sha256'), ('lkl-core.elf', 'elf_sha256')):
        digest = hashlib.sha256((directory / name).read_bytes()).hexdigest()
        if digest != manifest[key]:
            raise ValueError(name + ' does not match its manifest')
        hashes[key] = digest
    record = dict(publication_version=1, version=version, **hashes)
    # Exclusive creation is the publication boundary; never replace a seal.
    with (directory / MARKER).open('x') as stream:
        stream.write(json.dumps(record, sort_keys=True, indent=2) + '\n')
    return record


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    action = parser.add_mutually_exclusive_group(required=True)
    action.add_argument('--check', type=Path)
    action.add_argument('--seal', type=Path)
    parser.add_argument('--version', default='')
    args = parser.parse_args()
    try:
        if args.check is not None:
            check_open(args.check, args.version)
        else:
            print(json.dumps(seal(args.seal, args.version), sort_keys=True))
    except (ValueError, OSError, KeyError) as error:
        parser.exit(1, str(error) + '\n')


if __name__ == '__main__':
    main()
