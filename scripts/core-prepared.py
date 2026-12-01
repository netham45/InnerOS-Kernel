#!/usr/bin/env python3
"""Sealed prepared Ubuntu root for slot guests (Wine + Steam packages installed once), reused with a fresh copy per run.

  seal    --slot N [--host kvmhost]   power the running guest off, copy its work image (sparse) to <vm>/home/builder/lkl-inputs/rootfs.prepared.ext4, stream a gzip of it to
                                       kvmhost:/root/klkl/images/<name>.ext4.gz and record sha256 of the RAW image in kvmhost:/root/klkl/images/<name>.sha256
  stage   --slot N --name NAME        (after the slot VM was reset) fetch the sealed image from kvmhost into the slot VM
  rerun   --slot N --ssh-port P [--from-host]       restart the LKL guest from the sealed image in the SAME slot VM: halt + reset the core, dd the sealed image over a fresh work image, init, boot.
                                       The kernel module and the blob stay loaded: only the root disk is fresh (about a minute, no apt).
Needs a guest started by core-interactive.py up (names/paths are discovered from the newest core-k6 work image).  Always under the slot owner guard.
"""
import argparse
import re
import shlex
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
KEY = str(Path.home() / 'lkl-freebsd/vm/id_ed25519')
GUEST = '/home/builder/lkl-kernel'
INPUTS = '/home/builder/lkl-inputs'
SEALED_VM = f'{INPUTS}/rootfs.prepared.ext4'
CTL = f'{GUEST}/tools/lklctl/lklctl'
DISK_BYTES = 16 << 30       # the interactive guests use --disk-size 16G (the sealed images were taken from such a disk)


def ssh_bsd_argv(slot, host):
    return ['ssh', '-i', KEY, '-o', 'IdentitiesOnly=yes', '-o', 'BatchMode=yes', '-o', 'StrictHostKeyChecking=no', '-o', 'UserKnownHostsFile=/dev/null', '-o', 'LogLevel=ERROR',
            '-o', f'ProxyCommand=ssh -i {KEY} -o IdentitiesOnly=yes -o BatchMode=yes {host} -W %h:%p', '-p', f'23{slot}0', 'root@127.0.0.1']


def gunzip_dd_script(dest):
    """POSIX-sh fragment: stdin (gzip) -> sparse file `dest`; exits nonzero if gunzip OR dd failed (sh has no pipefail: the status of the first stage goes through a temp file).  Pure."""
    return (f'rc=$(mktemp); (gunzip -c; echo $? > "$rc") | dd of={dest} bs=1048576 conv=sparse 2>/dev/null; d=$?; g=$(cat "$rc"); rm -f "$rc"; '
            f'[ "$d" -eq 0 ] && [ "$g" = 0 ]')


def local_pipefail(cmd):
    """Run a local pipeline with pipefail (the status of the LAST command alone would hide a dead producer)."""
    return subprocess.run(['bash', '-o', 'pipefail', '-c', cmd], capture_output=True, text=True, timeout=7200)


def seal_pipeline(slot, host, name, sha, src=SEALED_VM):
    """Shell pipeline: gzip of the sealed image out of the slot VM into kvmhost:/root/klkl/images (tmp + mv, then the sha record).  Pure."""
    bsd_ssh = ' '.join(shlex.quote(x) if ' ' in x or '%' in x else x for x in ssh_bsd_argv(slot, host))
    return (f'{bsd_ssh} "gzip -1 < {src}" | ssh -i {KEY} -o IdentitiesOnly=yes -o BatchMode=yes {host} '
            f'"cat > /root/klkl/images/{name}.ext4.gz.tmp && mv /root/klkl/images/{name}.ext4.gz.tmp /root/klkl/images/{name}.ext4.gz && echo {sha} > /root/klkl/images/{name}.sha256"')


def stage_pipeline(slot, host, name):
    """Shell pipeline: kvmhost image -> slot VM sparse file; prints the raw sha256 of what was written.  Pure."""
    bsd_ssh = ' '.join(shlex.quote(x) if ' ' in x or '%' in x else x for x in ssh_bsd_argv(slot, host))
    return (f'ssh -i {KEY} -o IdentitiesOnly=yes -o BatchMode=yes {host} "cat /root/klkl/images/{name}.ext4.gz" | {bsd_ssh} '
            + shlex.quote(f'rm -f {SEALED_VM}; {gunzip_dd_script(SEALED_VM)} && chmod 444 {SEALED_VM} && sha256 -q {SEALED_VM}'))


def rerun_stream_pipeline(slot, host, name, work):
    """Shell pipeline: kvmhost gzip -> sparse work image in the slot VM (no intermediate sealed copy).  Pure."""
    bsd_ssh = ' '.join(shlex.quote(x) if ' ' in x or '%' in x else x for x in ssh_bsd_argv(slot, host))
    return (f'ssh -i {KEY} -o IdentitiesOnly=yes -o BatchMode=yes {host} "cat /root/klkl/images/{name}.ext4.gz" | {bsd_ssh} '
            + shlex.quote(gunzip_dd_script(work)))


def verify_sha(got, want):
    """True only for two identical, well-formed sha256 hex digests (an empty or malformed value never verifies)."""
    ok = lambda v: bool(re.fullmatch(r'[0-9a-f]{64}', v or ''))
    return ok(got) and ok(want) and got == want


def guard(slot):
    r = subprocess.run([sys.executable, str(ROOT / 'scripts/slot_owner_guard.py'), str(slot), 'Contract'], capture_output=True, text=True)
    if r.returncode:
        sys.exit(r.stdout + r.stderr)


def bsd(slot, host, cmd, timeout=3600, check=True):
    argv = ['ssh', '-i', KEY, '-o', 'IdentitiesOnly=yes', '-o', 'BatchMode=yes', '-o', 'StrictHostKeyChecking=no', '-o', 'UserKnownHostsFile=/dev/null', '-o', 'LogLevel=ERROR',
            '-o', f'ProxyCommand=ssh -i {KEY} -o IdentitiesOnly=yes -o BatchMode=yes {host} -W %h:%p', '-p', f'23{slot}0', 'root@127.0.0.1', cmd]
    r = subprocess.run(argv, capture_output=True, text=True, timeout=timeout)
    if check and r.returncode:
        sys.exit(f'bsd command failed rc={r.returncode}: {cmd}\n{r.stdout[-500:]}\n{r.stderr[-500:]}')
    return r


def find_work(slot, host):
    out = bsd(slot, host, f'ls -t {GUEST}/build/*.ext4 {GUEST}/build/interactive-ubuntu-*-cidata.img 2>/dev/null | head -5').stdout.split()
    work = [p for p in out if 'interactive-ubuntu' in p]
    if not work:
        sys.exit('no interactive work image or seed found in the slot VM (core-interactive.py up first)')
    # a refused/failed rerun removes the work image; the run id (and so the path) is still recorded by the seed next to it
    return re.sub(r'(-cidata\.img|\.ext4)$', '', work[0]) + '.ext4'


def guest_poweroff(host, port):
    subprocess.run(['ssh', '-J', host, '-p', str(port), '-i', KEY, '-o', 'IdentitiesOnly=yes', '-o', 'BatchMode=yes', '-o', 'StrictHostKeyChecking=no', '-o', 'UserKnownHostsFile=/dev/null',
                    '-o', 'ConnectTimeout=15', 'ubuntu@127.0.0.1', 'sudo systemctl poweroff'], capture_output=True, text=True, timeout=60)


def stop_core(slot, host):
    r = bsd(slot, host, f'{CTL} halt; echo HALT=$?; {CTL} reset; echo RESET=$?', check=False)
    if 'HALT=0' not in r.stdout or 'RESET=0' not in r.stdout:
        sys.exit('halt/reset failed: ' + r.stdout[-300:])


def cmd_seal(a):
    guard(a.slot)
    work = find_work(a.slot, a.host)
    size = int(bsd(a.slot, a.host, f'stat -f %z {work}').stdout.strip())
    if size != DISK_BYTES:
        sys.exit(f'REFUSED: work image is {size} bytes, not {DISK_BYTES}: a short disk silently loses writes beyond its end; it cannot be sealed')
    guest_poweroff(a.host, a.ssh_port or 2300 + 10 * a.slot + 2)
    import time
    time.sleep(8)
    stop_core(a.slot, a.host)
    # NO intermediate copy: the slot VM disk (22 GB: base 4 GB + 11 GB work image) has no room for a second image; the earlier `dd ... | tail -1` hid the ENOSPC (the copy stopped at ~7.9 GB and the damaged image was sealed): gzip reads the powered-off work image directly and the sha256 is of that same file
    sha = bsd(a.slot, a.host, f'sha256 -q {work}').stdout.strip()
    name = a.name
    # stream a gzip of the sealed image to kvmhost (never a full raw copy)
    r = local_pipefail(seal_pipeline(a.slot, a.host, name, sha, work))
    if r.returncode:
        sys.exit('seal upload failed: ' + r.stderr[-300:])
    print(r.stdout, r.stderr[-300:])
    print(f'SEALED name={name} raw_sha256={sha} source_work={work}')


def cmd_stage(a):
    if a.dry_run:
        print(stage_pipeline(a.slot, a.host, a.name))
        return
    guard(a.slot)
    r = local_pipefail(stage_pipeline(a.slot, a.host, a.name))
    want = subprocess.run(['ssh', '-i', KEY, '-o', 'IdentitiesOnly=yes', '-o', 'BatchMode=yes', a.host, f'cat /root/klkl/images/{a.name}.sha256'], capture_output=True, text=True).stdout.strip()
    got = r.stdout.strip().splitlines()[-1] if r.stdout.strip() else ''
    if not verify_sha(got, want):
        bsd(a.slot, a.host, f'rm -f {SEALED_VM}', check=False)      # a mismatching image is never left behind to be used by `rerun`
        sys.exit(f'REFUSED: staged image sha256 {got!r} != recorded {want!r}; removed')
    print('staged', a.name, 'sha256', got)


def cmd_rerun(a):
    guard(a.slot)
    work = find_work(a.slot, a.host)
    if a.ssh_port:
        guest_poweroff(a.host, a.ssh_port)
    import time
    time.sleep(6)
    stop_core(a.slot, a.host)
    if a.from_host:       # stream the gzip from kvmhost straight into the work image: no second 9 GB copy in the (22 GB) slot VM; gzip's CRC guards the transfer
        bsd(a.slot, a.host, f'rm -f {work}', check=False)
        r = local_pipefail(rerun_stream_pipeline(a.slot, a.host, a.name, work))
        if r.returncode:
            sys.exit('stream of the sealed image failed: ' + r.stderr[-300:])
        bsd(a.slot, a.host, f'truncate -s {DISK_BYTES} {work}')       # dd conv=sparse leaves a zero tail unwritten: extend to the full disk size (the recorded sha256 is of the full-size image)
        want = subprocess.run(['ssh', '-i', KEY, '-o', 'IdentitiesOnly=yes', '-o', 'BatchMode=yes', a.host, f'cat /root/klkl/images/{a.name}.sha256'], capture_output=True, text=True).stdout.strip()
        got = bsd(a.slot, a.host, f'sha256 -q {work}').stdout.strip()      # a truncated/failed stream (gunzip dies inside the remote pipe, dd still exits 0) must never be booted
        if not verify_sha(got, want):
            bsd(a.slot, a.host, f'rm -f {work}', check=False)
            sys.exit(f'REFUSED: streamed work image sha256 {got!r} != recorded {want!r}; removed')
        bsd(a.slot, a.host, f'{CTL} init; echo INIT=$?')
    else:
        bsd(a.slot, a.host, f'rm -f {work}; dd if={SEALED_VM} of={work} bs=1m conv=sparse 2>&1 | tail -1; truncate -s {DISK_BYTES} {work}; {CTL} init; echo INIT=$?')
    # reuse the boot command of the original `up` (kept in the follower/boot log header is not available): rebuild it exactly like core-interactive.boot_script
    sys.path.insert(0, str(ROOT / 'scripts'))
    import importlib.util
    spec = importlib.util.spec_from_file_location('ci', ROOT / 'scripts/core-interactive.py')
    ci = importlib.util.module_from_spec(spec); spec.loader.exec_module(ci)
    k6 = ci.k6
    seed = work.replace('.ext4', '-cidata.img')
    memory_mib = k6.DEFAULT_MEMORY_MIB if a.memory_mib is None else a.memory_mib
    boot = k6.boot_command(CTL, work, seed, memory_mib, 2223, None, '0.0.0.0')
    log = work.replace('.ext4', '-rerun.boot')
    r = bsd(a.slot, a.host, f'cd {GUEST}; {k6.create_swap_image(work)} || exit 2; {boot} </dev/null >{log} 2>&1; echo BOOT_STATUS=$?; {CTL} state', check=False)
    print(r.stdout[-400:])
    sys.exit(0 if 'BOOT_STATUS=0' in r.stdout else 1)


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = p.add_subparsers(dest='cmd', required=True)
    for n in ('seal', 'stage', 'rerun'):
        s = sub.add_parser(n)
        s.add_argument('--slot', type=int, required=True)
        s.add_argument('--host', default='kvmhost')
        s.add_argument('--ssh-port', type=int)
        s.add_argument('--name', default='steam-apt9-root')
        s.add_argument('--memory-mib', type=int, help='LKL guest RAM (default: same as core-interactive)')
        s.add_argument('--dry-run', action='store_true', help='stage: print the pipeline and exit')
        s.add_argument('--from-host', action='store_true', help='rerun: stream the sealed gzip from kvmhost instead of the staged copy (needs ~9 GB less VM disk, ~3 min more)')
    a = p.parse_args()
    {'seal': cmd_seal, 'stage': cmd_stage, 'rerun': cmd_rerun}[a.cmd](a)


if __name__ == '__main__':
    main()
