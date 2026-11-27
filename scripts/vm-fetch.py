#!/usr/bin/env python3
"""Fetch only the pinned official image, verify compressed bytes, retain immutable base."""
import hashlib
import json
import lzma
import os
from pathlib import Path
import shutil
import subprocess
import urllib.request

ROOT = Path(__file__).resolve().parents[1]

def main():
    lock = json.loads((ROOT / 'sources.lock.json').read_text())['freebsd']
    directory = ROOT / 'vm'
    directory.mkdir(exist_ok=True)
    archive = directory / lock['url'].rsplit('/', 1)[1]
    if not archive.exists():
        temporary = archive.with_suffix('.download')
        with urllib.request.urlopen(lock['url'], timeout=60) as source, temporary.open('wb') as dest:
            shutil.copyfileobj(source, dest)
        temporary.rename(archive)
    with archive.open('rb') as source:
        digest = hashlib.file_digest(source, 'sha256').hexdigest()
    if digest != lock['sha256']:
        raise SystemExit(f'image checksum mismatch: {digest}')
    base = directory / 'freebsd-base.qcow2'
    if not base.exists():
        temporary = directory / 'freebsd-base.partial'
        with lzma.open(archive, 'rb') as source, temporary.open('wb') as dest:
            shutil.copyfileobj(source, dest)
        temporary.rename(base)
        base.chmod(0o444)
    overlay = directory / 'freebsd-work.qcow2'
    if not overlay.exists():
        subprocess.run(['qemu-img', 'create', '-f', 'qcow2', '-F', 'qcow2', '-b', str(base), str(overlay)], check=True)
        subprocess.run(['qemu-img', 'resize', str(overlay), '60G'], check=True)
    artifacts = ROOT / 'artifacts'
    artifacts.mkdir(exist_ok=True)
    (artifacts / 'image.json').write_text(json.dumps({**lock, 'verified_sha256': digest, 'base': str(base), 'overlay': str(overlay)}, indent=2) + '\n')
    print(f'Verified {archive.name}: {digest}', flush=True)

if __name__ == '__main__':
    main()
