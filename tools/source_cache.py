"""Resolve checksum-pinned assets from the public Kernel CI dependency mirror."""
import argparse
import hashlib
from pathlib import Path
import shutil
import sys
import tempfile
from urllib.error import HTTPError
from urllib.request import urlopen

MIRROR = 'https://github.com/netham45/InnerOS-Kernel/releases/download/deps-cache'


def verify(path, expected):
    with path.open('rb') as stream:
        actual = hashlib.file_digest(stream, 'sha256').hexdigest()
    if actual != expected:
        raise ValueError(f'{path}: SHA256 mismatch: expected {expected}, got {actual}')


def fetch(path, asset, expected, upstream=None):
    if path.is_file():
        verify(path, expected)
        return True
    try:
        response = urlopen(f'{MIRROR}/{asset}', timeout=120)
    except HTTPError as exc:
        if exc.code != 404:
            raise
        exc.close()
        if upstream is None:
            return False
        print(f'No mirror asset for {asset}; fetching {upstream}', file=sys.stderr)
        response = urlopen(upstream, timeout=120)
    with response:
        path.parent.mkdir(parents=True, exist_ok=True)
        with tempfile.TemporaryDirectory(dir=path.parent) as directory:
            staged = Path(directory) / path.name
            with staged.open('wb') as stream:
                shutil.copyfileobj(response, stream)
            verify(staged, expected)
            staged.replace(path)
    return True


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('path', type=Path)
    parser.add_argument('asset')
    parser.add_argument('sha256')
    parser.add_argument('upstream', nargs='?')
    args = parser.parse_args()
    if not fetch(args.path, args.asset, args.sha256, args.upstream):
        sys.exit(44)  # Mirror miss: the caller can use its authenticated git path.


if __name__ == '__main__':
    main()
