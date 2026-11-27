#!/usr/bin/env python3
"""Run on kvmhost: download official FreeBSD inputs and verify their manifests."""
import argparse
import hashlib
import json
import lzma
from pathlib import Path
import shutil
import urllib.request

DIRECTORY = Path('/root/klkl/images')


def download(url, target):
    if target.exists():
        return
    partial = target.with_suffix(target.suffix + '.partial')
    with urllib.request.urlopen(url, timeout=120) as source, partial.open('wb') as output:
        shutil.copyfileobj(source, output)
    partial.rename(target)


def digest(path):
    with path.open('rb') as stream:
        return hashlib.file_digest(stream, 'sha256').hexdigest()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--tier', choices=('14', '11', '11.0'), help='fetch one verified tier')
    args = parser.parse_args()
    DIRECTORY.mkdir(parents=True, exist_ok=True)
    manifest_path = DIRECTORY / 'SHA256.json'
    rows = json.loads(manifest_path.read_text()) if manifest_path.exists() else {}
    for tier, base, name, release in [
        ('14', 'https://download.freebsd.org/releases/VM-IMAGES/14.4-RELEASE/amd64/Latest/',
         'FreeBSD-14.4-RELEASE-amd64-ufs.qcow2.xz', 'https://download.freebsd.org/releases/amd64/14.4-RELEASE/'),
        ('11', 'https://archive.freebsd.org/old-releases/VM-IMAGES/11.4-RELEASE/amd64/Latest/',
         'FreeBSD-11.4-RELEASE-amd64.qcow2.xz', 'https://archive.freebsd.org/old-releases/amd64/11.4-RELEASE/'),
        ('11.0', 'https://archive.freebsd.org/old-releases/VM-IMAGES/11.0-RELEASE/amd64/Latest/',
         'FreeBSD-11.0-RELEASE-amd64.qcow2.xz', 'https://archive.freebsd.org/old-releases/amd64/11.0-RELEASE/'),
    ]:
        if args.tier is not None and tier != args.tier:
            continue
        manifest = urllib.request.urlopen(base + 'CHECKSUM.SHA256', timeout=120).read().decode()
        (DIRECTORY / ('CHECKSUM-' + tier + '.SHA256')).write_text(manifest)
        expected = next(line.rsplit('=', 1)[1].strip() for line in manifest.splitlines() if '(' + name + ')' in line)
        archive = DIRECTORY / name
        existing = Path('/root/lkl-freebsd/vm') / name
        if not archive.exists() and tier in ('11', '14') and existing.exists():
            shutil.copyfile(existing, archive)
        download(base + name, archive)
        actual = digest(archive)
        if actual != expected:
            raise RuntimeError(f'image checksum mismatch: {archive}: {actual} != {expected}')
        raw = DIRECTORY / ('official-' + tier + '.qcow2')
        if not raw.exists():
            partial = raw.with_suffix('.partial')
            with lzma.open(archive) as source, partial.open('wb') as output:
                shutil.copyfileobj(source, output)
            partial.rename(raw)
        if not raw.is_symlink():
            raw.chmod(0o444)
        download(release + 'MANIFEST', DIRECTORY / (tier + '-MANIFEST'))
        download(release + 'src.txz', DIRECTORY / (tier + '-src.txz'))
        source_hash = digest(DIRECTORY / (tier + '-src.txz'))
        expected_source = next(line.split()[1] for line in (DIRECTORY / (tier + '-MANIFEST')).read_text().splitlines() if line.split()[0] == 'src.txz')
        if source_hash != expected_source:
            raise RuntimeError('source archive checksum mismatch: ' + tier)
        rows.setdefault(tier, {}).update({'url': base + name, 'manifest_url': base + 'CHECKSUM.SHA256',
                      'sha256': actual, 'official_qcow2_sha256': digest(raw),
                      'src_url': release + 'src.txz', 'src_sha256': source_hash,
                      'src_manifest_url': release + 'MANIFEST'})
        (DIRECTORY / 'SHA256.json').write_text(json.dumps(rows, indent=2) + '\n')
        print(json.dumps(rows[tier]), flush=True)


if __name__ == '__main__':
    main()
