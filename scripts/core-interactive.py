#!/usr/bin/env python3
"""Interactive Ubuntu guest on the in-kernel core: bring it up like a K6 run (same image, seed, init=systemd, network) and LEAVE IT RUNNING.

  scripts/core-interactive.py up   --slot 3 --tier 14 --blob build/core-vX/lkl-core.bin [--seed-local build/k6-seed/cidata.img] [--ssh-port 2332] [--memory-mib 6144]
  scripts/core-interactive.py down --slot 3 [--poweroff-guest] [--reset-slot]

`up` runs K6's bring-up steps (VM up with a kvmhost forward, stage-inputs, sync of the banked blob + bundle + loader + lklctl, frozen ABI, native build), then
copies the canonical image and seed, loads the module, INITs, BOOTs and returns.  No probes, no halt, no teardown.  The guest's sshd is then reachable
from the workstation through kvmhost:  ssh -J kvmhost -p <ssh-port> -i <key> ubuntu@127.0.0.1   (key-only; passwordless sudo).  The forward is bound to
127.0.0.1 on kvmhost (the harness rule), hence -J.  The blob must live inside this checkout (the harness syncs repo-relative paths): run from a
`git archive <commit>` checkout of the sealed release, with the sealed blob and its bundle/ copied under build/.
`down` halts the core (optionally asks the guest to power off first), resets the core, unloads the module and (with --reset-slot) resets the slot VM, which
discards the disposable image: nothing the guest wrote persists.  Never run it on a slot another agent uses.
"""
import argparse
import importlib.util
import json
import shlex
import subprocess
import sys
import time
import types
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'scripts/kvm-kmod'))
sys.path.insert(0, str(ROOT / 'scripts'))
_spec = importlib.util.spec_from_file_location('core_k6', ROOT / 'scripts/core-k6.py')
k6 = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(k6)
from k6_probes import default_key   # noqa: E402

HARNESS = ROOT / 'scripts/kvm-kmod.py'
RUN_ID = 'interactive-ubuntu'      # prefix: every `up` gets its own run id (and so its own banked blob copy, work image and log); nothing is ever overwritten or deleted


def mgmt_port(slot):
    return 2300 + slot * 10


GUEST_USER = 'ubuntu'                   # the cloud-init default user of the image (`users: - default`): ubuntu, debian, fedora, arch (scripts/distro/lkl-up.py sets it)
IMAGE_BYTES = 4 << 30                   # the canonical Ubuntu image (rootfs.base.ext4) is a 4 GiB ext4 file system
MAX_DISK_BYTES = 16 << 30


def parse_size(text):
    """'12G' / '8192M' / '4096' (MiB) -> bytes, a whole number of MiB, strictly larger than the canonical image."""
    t = str(text).strip().upper()
    mult = {'G': 1 << 30, 'M': 1 << 20}.get(t[-1:], None)
    try:
        n = int(t[:-1] if mult else t)
    except ValueError:
        raise ValueError(f'bad disk size {text!r} (use e.g. 12G or 8192M)')
    size = n * (mult or (1 << 20))
    if size <= IMAGE_BYTES or size > MAX_DISK_BYTES:
        raise ValueError(f'disk size {text!r}: must be larger than the 4 GiB image and at most 16 GiB')
    return size


def new_run_id():
    return time.strftime(RUN_ID + '-%Y%m%dT%H%M%S')


def make_args(opts):
    return types.SimpleNamespace(
        slot=opts.slot, tier=opts.tier, host=opts.host, blob=opts.blob, seed_guest='/home/builder/lkl-inputs/cidata.img', seed_local=opts.seed_local,
        run_id=getattr(opts, 'run_id', None) or new_run_id(), memory_mib=opts.memory_mib, disk_bytes=getattr(opts, 'disk_bytes', None), runtime_port=2223, vnc_port=None, bind='0.0.0.0', init_timeout=300, poweroff_wait=240, probes=False,
        source_tree=None, exploratory_test_blob=getattr(opts, 'exploratory_test_blob', False), stall_timeout=120, stall_min_syscalls=1000, run_budget=900)


def prepare_script(args, names, blob_sha256):
    """The guest /bin/sh script, part 1: canonical image check, private copies, install + load, INIT.  No background process (see follower_command).  Pure (host-testable)."""
    ctl = f'{k6.native_root(args)}/tools/lklctl/lklctl'
    q = shlex.quote
    seed_src = f'{k6.GUEST}/{args.seed_local}' if args.seed_local else args.seed_guest
    # --disk-size: the private copy is extended (sparse) before BOOT, so the virtio disk has the larger capacity from the start; the ext4 inside is grown
    # online by `up` once the guest answers (grow_filesystem).
    grow = f"truncate -s {args.disk_bytes} {q(names['work'])} || exit 2\n" if getattr(args, 'disk_bytes', None) else ''
    return f"""set -u
cd {k6.GUEST}
before=$(sha256 -q {k6.CANONICAL}); [ "$before" = {k6.IMAGE_SHA256} ] || {{ echo CANONICAL_MISMATCH; exit 2; }}
cp {k6.CANONICAL} {q(names['work'])} || exit 2
{grow}cp {q(seed_src)} {q(names['seed_private'])} || exit 2
{k6.create_swap_image(names['work'])} || exit 2
install -m 600 {q(names['blob'])} /boot/modules/lkl-core.bin || exit 2
[ "$(sha256 -q /boot/modules/lkl-core.bin)" = {blob_sha256} ] || exit 2
kldload {k6.kmod_root(args)}/kmod/lkl_loader/lkl_loader.ko || exit 2
{ctl} init || exit 2
"""


def follower_command(args, names):
    """The log follower, started from its own management ssh session and NOT from a harness `run`: `run` wraps its script in FreeBSD timeout(1), which
    becomes a reaper and waits for every descendant, so a follower started inside it would hold `run` until the 900 s timeout kills it."""
    ctl = f'{k6.native_root(args)}/tools/lklctl/lklctl'
    return f"nohup {ctl} logs --follow --output {shlex.quote(names['log'])} </dev/null >/dev/null 2>&1 &"


def boot_script(args, names):
    """The guest /bin/sh script, part 2: BOOT (output to its own log) and the state.  No background process.  Pure (host-testable)."""
    ctl = f'{k6.native_root(args)}/tools/lklctl/lklctl'
    boot = k6.boot_command(ctl, names['work'], names['seed_private'], args.memory_mib, args.runtime_port, None, '0.0.0.0')
    q = shlex.quote
    return f"""set -u
cd {k6.GUEST}
{boot} </dev/null >{q(names['log'] + '.boot')} 2>&1; boot_status=$?
echo BOOT_STATUS=$boot_status
[ $boot_status -eq 0 ] || cat {q(names['log'] + '.boot')}
{ctl} state
"""


def harness(slot, host, argv, timeout=None):
    cmd = [sys.executable, str(HARNESS), argv[0], '--slot', str(slot), '--host', host, *argv[1:]]
    return subprocess.run(cmd, cwd=ROOT, capture_output=True, text=True, timeout=timeout)


def management(slot, host, remote, timeout):
    key = default_key()
    cmd = ['ssh', '-i', str(key), '-o', 'BatchMode=yes', '-o', 'IdentitiesOnly=yes', '-o', 'StrictHostKeyChecking=no', '-o', 'UserKnownHostsFile=/dev/null',
           '-o', 'ConnectTimeout=15', '-o', f'ProxyCommand=ssh -o BatchMode=yes {shlex.quote(host)} -W %h:%p', '-p', str(mgmt_port(slot)), 'root@127.0.0.1',
           '/bin/sh -c ' + shlex.quote(remote)]
    return subprocess.run(cmd, capture_output=True, text=True, timeout=timeout)


def cmd_up(opts):
    opts.disk_bytes = parse_size(opts.disk_size) if opts.disk_size else None
    args = make_args(opts)
    args.blob_sha256 = k6.bank(args)
    names, steps = k6.plan(args)
    for name, argv in steps:
        if name in ('run-pid1', 'post-cleanup'):
            continue
        if name == 'up':
            argv = [*argv, '--forward', f'{opts.ssh_port}:{args.runtime_port}']
        r = harness(opts.slot, opts.host, argv)
        last = [line for line in r.stdout.splitlines() if line.startswith('{')][-1:]
        print(name, 'rc', r.returncode, (last[0][:200] if last else r.stderr[:200]), flush=True)
        if r.returncode != 0:
            return 1
    r = harness(opts.slot, opts.host, ['run', '--timeout', '900', '--', prepare_script(args, names, args.blob_sha256)], timeout=1000)
    print('prepare rc', r.returncode, r.stdout[-300:], flush=True)
    if r.returncode != 0:
        return 1
    f = management(opts.slot, opts.host, follower_command(args, names), 60)
    print('follower rc', f.returncode, flush=True)
    r = harness(opts.slot, opts.host, ['run', '--timeout', '900', '--', boot_script(args, names)], timeout=1000)
    print(r.stdout[-1500:])
    key = default_key()
    if 'BOOT_STATUS=0' in r.stdout and args.disk_bytes:
        print('resize2fs', grow_filesystem(opts, key), flush=True)
    print(f'ssh -J {opts.host} -p {opts.ssh_port} -i {key} -o IdentitiesOnly=yes -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null {GUEST_USER}@127.0.0.1')
    return 0 if 'BOOT_STATUS=0' in r.stdout else 1


def guest_ssh_argv(opts, key, remote):
    return ['ssh', '-J', opts.host, '-p', str(opts.ssh_port), '-i', str(key), '-o', 'IdentitiesOnly=yes', '-o', 'BatchMode=yes', '-o', 'StrictHostKeyChecking=no',
            '-o', 'UserKnownHostsFile=/dev/null', '-o', 'ConnectTimeout=15', f'{GUEST_USER}@127.0.0.1', remote]


GROW_COMMAND = 'sudo resize2fs "$(findmnt -n -o SOURCE /)" && df -h /'


def grow_filesystem(opts, key, wait_s=300):
    """--disk-size: wait (bounded) for the guest sshd, then grow the mounted root ext4 online to the enlarged device.  Returns the command output or an error text."""
    deadline = time.monotonic() + wait_s
    while True:
        r = subprocess.run(guest_ssh_argv(opts, key, GROW_COMMAND), capture_output=True, text=True, timeout=120)
        if r.returncode == 0:
            return r.stdout.strip()[-300:]
        if 'resize2fs' in r.stderr + r.stdout or time.monotonic() > deadline:
            return f'FAILED rc={r.returncode}: {(r.stdout + r.stderr).strip()[-300:]}'
        time.sleep(5)


def cmd_down(opts):
    ctl = f'{k6.GUEST}/tools/lklctl/lklctl'
    if opts.poweroff_guest:
        key = default_key()
        subprocess.run(['ssh', '-J', opts.host, '-p', str(opts.ssh_port), '-i', str(key), '-o', 'IdentitiesOnly=yes', '-o', 'BatchMode=yes', '-o', 'StrictHostKeyChecking=no',
                        '-o', 'UserKnownHostsFile=/dev/null', '-o', 'ConnectTimeout=15', f'{GUEST_USER}@127.0.0.1', 'sudo systemctl poweroff'], capture_output=True, text=True, timeout=60)
    r = management(opts.slot, opts.host, f'{ctl} halt; echo HALT=$?; {ctl} reset; echo RESET=$?; pkill -f "lklctl logs --follow"; sleep 1; kldunload lkl_loader; echo UNLOAD=$?', 300)
    print(r.stdout, r.stderr[-300:])
    # The log follower holds the control device open: it is stopped before kldunload (a loaded follower makes kldunload EBUSY).  With --reset-slot a failed unload
    # is reported but does not fail the shutdown, the VM overlay is discarded below.
    ok = 'HALT=0' in r.stdout and 'RESET=0' in r.stdout and ('UNLOAD=0' in r.stdout or opts.reset_slot)
    if opts.reset_slot:
        rr = harness(opts.slot, opts.host, ['reset'], timeout=300)
        print('slot reset rc', rr.returncode, (rr.stdout or '')[-300:], (rr.stderr or '')[-300:])
        ok = ok and rr.returncode == 0
    return 0 if ok else 1


def main(argv=None):
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = p.add_subparsers(dest='cmd', required=True)
    for name in ('up', 'down'):
        s = sub.add_parser(name)
        s.add_argument('--slot', type=int, choices=range(1, 7), required=True)
        s.add_argument('--host', default='kvmhost')
        s.add_argument('--ssh-port', type=int, default=None, help='kvmhost loopback port forwarded to the guest sshd (default 2300+10*slot+2)')
    u = sub.choices['up']
    u.add_argument('--tier', choices=('11', '11.0', '14'), default='14')
    u.add_argument('--blob', type=Path, required=True, help='sealed production blob (inside this checkout; its bundle/ sibling is used)')
    u.add_argument('--exploratory-test-blob', action='store_true',
                   help='NOT acceptance: explicitly allow a TEST blob, with the same sealed-bundle validation as core-k6')
    u.add_argument('--seed-local', type=Path, default=Path('build/k6-seed/cidata.img'))
    u.add_argument('--memory-mib', type=int, default=k6.DEFAULT_MEMORY_MIB)
    u.add_argument('--disk-size', default=None, help='grow the guest root disk to this size before boot (e.g. 12G; > 4G, <= 16G); the ext4 is resize2fs-ed online when the guest is up')
    d = sub.choices['down']
    d.add_argument('--poweroff-guest', action='store_true', help='ask the guest to power off first (orderly PID 1 exit)')
    d.add_argument('--reset-slot', action='store_true', help='also reset the slot VM (discards the overlay and the disposable image)')
    opts = p.parse_args(argv)
    if opts.ssh_port is None:
        opts.ssh_port = mgmt_port(opts.slot) + 2
    return cmd_up(opts) if opts.cmd == 'up' else cmd_down(opts)


if __name__ == '__main__':
    sys.exit(main())
