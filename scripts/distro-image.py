#!/usr/bin/env python3
"""Stock distribution disk images for the in-kernel core (docs/PS5_WAYLAND_VENUS_PULSE_PLAN.md 3.15, B12 "image tooling").

The images are the distributions' OWN cloud images, unmodified: downloaded over HTTPS from the vendor, checked against the vendor's published checksum, converted to a raw disk with
`qemu-img convert` (no content change) and described by a manifest (source URL, vendor checksum, raw sha256, GPT layout, the root partition, its filesystem and the mount data BOOT needs).
Nothing is written into them; every boot works on a private copy.  Only the DISK is stock: the guest user/ssh key come from the NoCloud seed the K6 harness already attaches.

  scripts/distro-image.py list
  scripts/distro-image.py fetch NAME [--dest DIR]       download + verify + convert + inspect, write DIR/NAME.json and DIR/NAME.raw (default DIR build/distro)
  scripts/distro-image.py inspect FILE                  GPT/filesystem description of a raw disk (JSON on stdout)
  scripts/distro-image.py push NAME [--host kvmhost]    copy NAME.json/.qcow2 to the VM host (/root/klkl/distro) and convert THERE to a sparse raw; verifies its sha256

The partition table is parsed here (no root needed): the root partition is the one with the Linux x86-64 root type GUID, else the largest Linux-filesystem partition whose filesystem is
ext4/btrfs/xfs.  `boot` in the manifest is what `lklctl boot` gets: --root-part N --root-fstype T [--root-opts DATA].
"""
import argparse
import hashlib
import json
import re
import struct
import subprocess
import sys
import urllib.request
import uuid
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
HOST_DIR = '/root/klkl/distro'

# name -> source.  `checksum` = (file URL, algorithm).  `root_opts` is the mount data the distribution's own fstab uses for the root (the core cannot read fstab before it mounts).
DISTROS = {
    'debian13': dict(
        title='Debian 13 (trixie) generic cloud image',
        url='https://cloud.debian.org/images/cloud/trixie/latest/debian-13-generic-amd64.qcow2',
        checksum=('https://cloud.debian.org/images/cloud/trixie/latest/SHA512SUMS', 'sha512'), root_opts='', ssh_user='debian'),
    'arch': dict(
        title='Arch Linux cloud image (cloudimg)',
        url='https://geo.mirror.pkgbuild.com/images/latest/Arch-Linux-x86_64-cloudimg.qcow2',
        checksum=('https://geo.mirror.pkgbuild.com/images/latest/Arch-Linux-x86_64-cloudimg.qcow2.SHA256', 'sha256'), root_opts='', ssh_user='arch'),
    'fedora43': dict(
        title='Fedora Cloud Base 43 (Generic qcow2)',
        url='https://dl.fedoraproject.org/pub/fedora/linux/releases/43/Cloud/x86_64/images/Fedora-Cloud-Base-Generic-43-1.6.x86_64.qcow2',
        checksum=('https://dl.fedoraproject.org/pub/fedora/linux/releases/43/Cloud/x86_64/images/Fedora-Cloud-43-1.6-x86_64-CHECKSUM', 'sha256'), root_opts='subvol=root,compress=zstd:1', ssh_user='fedora', seed_path='/mnt/seed', network_route='0.0.0.0/0'),      # its fstab mounts a btrfs subvolume on /var: the seed cannot live under it
}

LINUX_ROOT_X86_64 = uuid.UUID('4f68bce3-e8cd-4db1-96e7-fbcaf984b709')
LINUX_FS = uuid.UUID('0fc63daf-8483-4772-8e79-3d69d8477de4')


def sha(path, algo):
    h = hashlib.new(algo)
    with open(path, 'rb') as f:
        for block in iter(lambda: f.read(8 << 20), b''):
            h.update(block)
    return h.hexdigest()


def fetch_text(url):
    with urllib.request.urlopen(url, timeout=120) as r:
        return r.read().decode()


def vendor_checksum(url, algo, filename):
    """The vendor checksum of `filename` from a SHA*SUMS / `sha256sum` / BSD-style CHECKSUM file."""
    text = fetch_text(url)
    for line in text.splitlines():
        m = re.match(r'^([0-9a-f]{%d})\s+\*?(\S+)$' % (128 if algo == 'sha512' else 64), line)         # coreutils
        if m and m.group(2) == filename:
            return m.group(1)
        m = re.match(r'^SHA(?:256|512) \((\S+)\) = ([0-9a-f]{64,128})$', line)                        # BSD tag (Fedora)
        if m and m.group(1) == filename:
            return m.group(2)
        m = re.match(r'^([0-9a-f]{%d})$' % (128 if algo == 'sha512' else 64), line.strip())            # a bare digest file (Arch .SHA256 holds `digest  name`; handled above)
        if m:
            return m.group(1)
    raise SystemExit(f'no {algo} checksum for {filename} in {url}')


def fs_type(f, start):
    """ext4/btrfs/xfs/vfat/unknown by superblock magic at the partition start (offset `start` bytes)."""
    f.seek(start + 1024 + 0x38)
    if f.read(2) == b'\x53\xef':
        return 'ext4'
    f.seek(start + 0x10040)
    if f.read(8) == b'_BHRfS_M':
        return 'btrfs'
    f.seek(start)
    head = f.read(4)
    if head == b'XFSB':
        return 'xfs'
    f.seek(start + 0x52)
    if f.read(5) == b'FAT32' or head[:3] == b'\xeb\x58\x90':
        return 'vfat'
    return 'unknown'


def inspect(path):
    with open(path, 'rb') as f:
        f.seek(512)
        hdr = f.read(92)
        if hdr[:8] != b'EFI PART':
            raise SystemExit(f'{path}: not a GPT disk')
        (_rev, _hs, _crc, _res, _cur, _bak, first, last, guid, entries_lba, nent, esize, _ecrc) = struct.unpack('<IIIIQQQQ16sQIII', hdr[8:92])
        parts = []
        for i in range(nent):
            f.seek(entries_lba * 512 + i * esize)
            e = f.read(esize)
            ptype = uuid.UUID(bytes_le=e[:16])
            if ptype.int == 0:
                continue
            lo, hi = struct.unpack('<QQ', e[32:48])
            name = e[56:128].decode('utf-16-le').rstrip('\0')
            parts.append(dict(number=i + 1, type=str(ptype), unique=str(uuid.UUID(bytes_le=e[16:32])), first_lba=lo, last_lba=hi, size_bytes=(hi - lo + 1) * 512, name=name,
                              fstype=fs_type(f, lo * 512)))
        parts.sort(key=lambda p: p['number'])
        root = [p for p in parts if uuid.UUID(p['type']) == LINUX_ROOT_X86_64]
        if not root:
            root = sorted((p for p in parts if uuid.UUID(p['type']) == LINUX_FS and p['fstype'] in ('ext4', 'btrfs', 'xfs')), key=lambda p: -p['size_bytes'])[:1]
        if len(root) != 1:
            raise SystemExit(f'{path}: cannot identify the root partition in {[(p["number"], p["type"], p["fstype"]) for p in parts]}')
    return dict(disk_guid=str(uuid.UUID(bytes_le=guid)), size_bytes=Path(path).stat().st_size, partitions=parts, root_partition=root[0]['number'], root_fstype=root[0]['fstype'])


def manifest_path(dest, name):
    return Path(dest) / f'{name}.json'


def cmd_fetch(a):
    d = DISTROS[a.name]
    dest = Path(a.dest)
    dest.mkdir(parents=True, exist_ok=True)
    qcow = dest / d['url'].rsplit('/', 1)[1]
    if not qcow.exists():
        print('downloading', d['url'], flush=True)
        subprocess.run(['curl', '-fL', '--retry', '3', '-o', str(qcow) + '.part', d['url']], check=True)
        Path(str(qcow) + '.part').rename(qcow)
    algo = d['checksum'][1]
    want = vendor_checksum(d['checksum'][0], algo, qcow.name)
    got = sha(qcow, algo)
    if got != want:
        raise SystemExit(f'{qcow.name}: {algo} {got} != vendor {want}')
    raw = dest / f'{a.name}.raw'
    subprocess.run(['qemu-img', 'convert', '-O', 'raw', str(qcow), str(raw)], check=True)
    info = inspect(raw)
    boot = dict(root_part=info['root_partition'], root_fstype=info['root_fstype'], root_opts=d['root_opts'])
    m = dict(name=a.name, title=d['title'], source=d['url'], vendor_checksum=dict(url=d['checksum'][0], algorithm=algo, value=want), qcow2_sha256=sha(qcow, 'sha256'), raw_sha256=sha(raw, 'sha256'),
             raw_bytes=raw.stat().st_size, ssh_user=d['ssh_user'], **{k: d[k] for k in ('seed_path', 'network_route') if k in d}, authenticity='HTTPS origin + the vendor checksum file from the same origin (PGP signatures not verified here)', layout=info, boot=boot)
    manifest_path(dest, a.name).write_text(json.dumps(m, indent=2) + '\n')
    print(json.dumps(dict(name=a.name, raw_sha256=m['raw_sha256'], boot=boot)))


def cmd_push(a):
    dest = Path(a.dest)
    m = json.loads(manifest_path(dest, a.name).read_text())
    qcow = dest / m['source'].rsplit('/', 1)[1]
    subprocess.run(['ssh', '-o', 'BatchMode=yes', a.host, f'mkdir -p {HOST_DIR}'], check=True)
    subprocess.run(['rsync', '-a', '--partial', str(qcow), f'{a.host}:{HOST_DIR}/'], check=True)
    remote_raw = f'{HOST_DIR}/{a.name}.raw'
    subprocess.run(['ssh', '-o', 'BatchMode=yes', a.host, f'qemu-img convert -O raw {HOST_DIR}/{qcow.name} {remote_raw}.part && mv {remote_raw}.part {remote_raw} && sha256sum {remote_raw}'], check=True, stdout=subprocess.PIPE)
    out = subprocess.run(['ssh', '-o', 'BatchMode=yes', a.host, f'sha256sum {remote_raw}'], check=True, capture_output=True, text=True).stdout.split()[0]
    if out != m['raw_sha256']:
        raise SystemExit(f'{a.host}:{remote_raw} sha256 {out} != manifest {m["raw_sha256"]}')
    print(f'{a.host}:{remote_raw} {out}')


def main():
    p = argparse.ArgumentParser()
    sub = p.add_subparsers(dest='cmd', required=True)
    sub.add_parser('list')
    f = sub.add_parser('fetch'); f.add_argument('name', choices=sorted(DISTROS)); f.add_argument('--dest', default=str(ROOT / 'build/distro'))
    i = sub.add_parser('inspect'); i.add_argument('file')
    q = sub.add_parser('push'); q.add_argument('name', choices=sorted(DISTROS)); q.add_argument('--host', default='kvmhost'); q.add_argument('--dest', default=str(ROOT / 'build/distro'))
    a = p.parse_args()
    if a.cmd == 'list':
        for n, d in sorted(DISTROS.items()):
            print(f'{n:10s} {d["title"]}\n           {d["url"]}')
    elif a.cmd == 'inspect':
        print(json.dumps(inspect(a.file), indent=2))
    elif a.cmd == 'fetch':
        cmd_fetch(a)
    else:
        cmd_push(a)


if __name__ == '__main__':
    sys.exit(main())
