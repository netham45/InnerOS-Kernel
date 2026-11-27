#!/usr/bin/env python3
"""distro/lkl-up.py: scripts/core-interactive.py `up`/`down` with a STOCK DISTRIBUTION DISK IMAGE as the guest's root (docs/PS5_WAYLAND_VENUS_PULSE_PLAN.md 3.15, B12).

The image is a GPT disk (scripts/distro-image.py): BOOT gets `--root-part N --root-fstype T [--root-opts DATA]` from its manifest; the NoCloud seed (guest user `ubuntu`, ssh key, static eth0) is the K6
harness's own.  Everything else (blob, loader, init=systemd, network, --disk-size, --memory-mib) is core-interactive's.

  scripts/distro/lkl-up.py up   --distro debian13 --slot 3 --tier 14 --blob build/core/lkl-core.bin --memory-mib 2048 --disk-size 8G
  scripts/distro/lkl-up.py down --slot 3 --poweroff-guest --reset-slot

The raw image is streamed from kvmhost (/root/klkl/distro/NAME.raw, `distro-image.py push`) into the FreeBSD slot VM and MOVED to the run's private work path (one copy on the slot disk); its sha256
is pinned in the K6 canonical-image check.  `--disk-size` extends the private copy before BOOT; the guest's own cloud-init (growpart / resize) grows the partition and filesystem.
"""
import importlib.util
import json
import os
import shlex
import subprocess
import sys
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]


def load(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


glu = load('gfx_lkl_up', ROOT / 'scripts/gfx/lkl-up.py')
ci = glu.ci
k6 = ci.k6
HOST_DIR = '/root/klkl/distro'


def manifest(name):
    for p in (ROOT / 'artifacts/images' / f'distro-{name}.json', ROOT / 'build/distro' / f'{name}.json'):
        if p.is_file():
            return json.loads(p.read_text())
    raise SystemExit(f'no manifest for distro {name!r} (scripts/distro-image.py fetch {name})')


def wait_cloud_init(opts, key, wait_s=900):
    """--disk-size: wait (bounded) for the guest sshd and cloud-init (it grows the partition and the filesystem), then report the root."""
    deadline = time.monotonic() + wait_s
    cmd = 'sudo cloud-init status --wait >/dev/null 2>&1; cloud-init status 2>&1 | head -2; findmnt -n -o SOURCE,FSTYPE,OPTIONS /; df -h / | tail -1'
    while True:
        r = subprocess.run(ci.guest_ssh_argv(opts, key, cmd), capture_output=True, text=True, timeout=wait_s + 60)
        if r.returncode == 0 or time.monotonic() > deadline:
            return (r.stdout + r.stderr).strip()[-400:]
        time.sleep(5)


def main():
    argv = sys.argv[1:]
    if '--distro' in argv:
        i = argv.index('--distro')
        name = argv[i + 1]
        del argv[i:i + 2]
        m = manifest(name)
        ci.GUEST_USER = m['ssh_user']                  # the cloud-init default user (the seed says `users: - default`)
        route = m.get('network_route')
        if route and argv[0] == 'up' and '--seed-local' not in argv:
            # cloud-init 25.x on Fedora (python 3.14) rejects `to: default` in a v2 route ("Address default is not a valid ip network"): the init-local stage fails and no user/keys exist.
            # A per-distro copy of the K6 seed with the explicit default route; the pinned Ubuntu seed is not touched.
            seed = ROOT / 'build/distro' / f'cidata-{name}.img'
            seed.parent.mkdir(parents=True, exist_ok=True)
            subprocess.run(['cp', str(ROOT / 'build/k6-seed/cidata.img'), str(seed)], check=True)
            text = subprocess.run(['mtype', '-i', str(seed), '::network-config'], check=True, capture_output=True, text=True).stdout
            assert 'to: default' in text
            tmp = seed.with_suffix('.network-config')
            tmp.write_text(text.replace('to: default', f'to: {route}'))
            subprocess.run(['mcopy', '-o', '-i', str(seed), str(tmp), '::network-config'], check=True)
            tmp.unlink()
            argv += ['--seed-local', str(seed.relative_to(ROOT))]
        seed_path = m.get('seed_path')
        if seed_path:
            # The distribution's own fstab may mount something over the default seed path before cloud-init runs (Fedora Cloud: a btrfs subvolume `var` on /var hides a seed mounted at
            # /var/lib/cloud/seed/nocloud by BOOT): put the read-only seed on a directory its fstab leaves alone.
            default = '/var/lib/cloud/seed/nocloud'
            k6.NOCLOUD_ARGS = k6.NOCLOUD_ARGS.replace(default, seed_path)
            boot_command = k6.boot_command
            k6.boot_command = lambda *a, **kw: boot_command(*a, **kw).replace(f':{default}:', f':{seed_path}:')
    elif argv and argv[0] == 'up':
        raise SystemExit('up needs --distro NAME')
    if argv and argv[0] == 'up':
        slot = int(argv[argv.index('--slot') + 1])
        host = argv[argv.index('--host') + 1] if '--host' in argv else 'kvmhost'
        glu.HOST_IMAGE = f'{HOST_DIR}/{name}.raw'
        glu.GUEST_IMAGE = f'/home/builder/lkl-inputs/{name}.raw'
        b = m['boot']
        cb = m.get('core_boot', {})
        extra = f"--root-part {b['root_part']} --root-fstype {b['root_fstype']}" + (f" --root-opts {b['root_opts']}" if b.get('root_opts') else '')
        for spec in cb.get('xmounts', []):                  # root assembly of an immutable distribution (plan 3.15, B14): bind/overlay/partition mounts the initramfs would do
            extra += ' --xmount ' + shlex.quote(spec)
        if cb.get('newroot'):
            extra += ' --newroot ' + shlex.quote(cb['newroot'])
        os.environ['K6_BOOT_EXTRA'] = (os.environ.get('K6_BOOT_EXTRA', '') + ' ' + extra).strip()
        if cb.get('no_seed') or cb.get('init'):               # no cloud-init in this distribution / PID 1 other than /sbin/init
            boot_command = k6.boot_command

            def boot_command_manifest(*a, **kw):
                args = shlex.split(boot_command(*a, **kw))
                if cb.get('no_seed'):
                    i = args.index('--mount')
                    del args[i:i + 2]
                if cb.get('init'):
                    for k in ('--init', '--init-arg'):
                        while k in args:
                            i = args.index(k)
                            del args[i:i + 2]
                    args += ['--init', cb['init']]
                    for item in cb.get('init_args') or [cb['init']]:
                        args += ['--init-arg', item]
                return shlex.join(args)
            k6.boot_command = boot_command_manifest
        if cb.get('no_seed'):
            def wait_ssh(opts, key, wait_s=900):
                deadline = time.monotonic() + wait_s
                cmd = 'findmnt -n -o SOURCE,FSTYPE,OPTIONS /; findmnt -n -o TARGET,SOURCE,FSTYPE /etc /var /home; systemctl is-system-running'
                while True:
                    r = subprocess.run(ci.guest_ssh_argv(opts, key, cmd), capture_output=True, text=True, timeout=wait_s + 60)
                    if r.returncode in (0, 1) and r.stdout.strip() or time.monotonic() > deadline:   # `is-system-running` exits 1 for degraded
                        return (r.stdout + r.stderr).strip()[-600:]
                    time.sleep(5)
            ci.grow_filesystem = wait_ssh
        original = ci.prepare_script

        def prepare(args, names, blob_sha256):
            sha = glu.stage_image(slot, host)
            if sha != m['raw_sha256']:
                raise SystemExit(f'{name}: the host copy sha256 {sha} is not the manifest {m["raw_sha256"]}')
            k6.CANONICAL, k6.IMAGE_SHA256 = glu.GUEST_IMAGE, sha
            script = original(args, names, blob_sha256)
            script = script.replace(f'cp {glu.GUEST_IMAGE} ', f'mv {glu.GUEST_IMAGE} ')      # one copy on the slot disk
            return script + glu.HOG
        ci.prepare_script = prepare
        if not b.get('no_seed'):
            ci.grow_filesystem = wait_cloud_init
        ci.IMAGE_BYTES = m["layout"]["size_bytes"]          # --disk-size must exceed the distribution's own disk
    return ci.main(argv)


if __name__ == '__main__':
    sys.exit(main())
