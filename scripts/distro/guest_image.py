"""distro/guest_image.py: a STOCK DISTRIBUTION DISK IMAGE as the guest root of the K5-family harness chain (core-k5 -> core-wayland-ubuntu -> core-session -> core-b9; B13, plan 3.15).

core-k5.NetworkQualification.setup boots the staged Ubuntu ext4 image whole-disk.  With K5_DISTRO=NAME (debian13, arch, fedora43; scripts/distro-image.py) it instead
  * streams /root/klkl/distro/NAME.raw from kvmhost into the slot VM (scripts/distro-image.py push) and pins its sha256 from the manifest,
  * stages a per-distribution copy of the K6 NoCloud seed where the distribution needs one (Fedora: explicit default route),
  * boots with `--root-part N --root-fstype T [--root-opts DATA]` and the seed's mount point / cmdline of the manifest,
  * names the guest user (the cloud-init default user of the distribution; `LKL_SSH_USER` / `SESSION_USER` default to it).
The distribution disk itself is never modified: users, keys, network and hostname come from the seed, exactly as for Ubuntu.
"""
import importlib.util
import json
import os
import subprocess
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
HOST_DIR = '/root/klkl/distro'
DEFAULT_SEED_PATH = '/var/lib/cloud/seed/nocloud'
INPUTS = '/home/builder/lkl-inputs'


def manifest(name):
    for p in (ROOT / 'artifacts/images' / f'distro-{name}.json', ROOT / 'build/distro' / f'{name}.json'):
        if p.is_file():
            return json.loads(p.read_text())
    raise SystemExit(f'no manifest for distro {name!r} (scripts/distro-image.py fetch {name})')


class Distro:
    def __init__(self, name):
        self.name = name
        self.m = manifest(name)
        self.user = self.m['ssh_user']
        self.seed_path = self.m.get('seed_path') or DEFAULT_SEED_PATH
        self.root_image = f'{INPUTS}/{name}.raw'
        self.root_sha256 = self.m['raw_sha256']
        self.seed_image = f'{INPUTS}/cidata-{name}.img' if self.m.get('network_route') else None

    @property
    def cmdline(self):
        base = f'loglevel=7 ds=nocloud;s=file://{self.seed_path}/'
        extra = ' '.join(x for x in (self.m.get('core_boot', {}).get('cmdline_extra'), os.environ.get('K5_CMDLINE_EXTRA')) if x)      # K5_CMDLINE_EXTRA: the controller's own kernel arguments (e.g. systemd.unit=multi-user.target)
        return f'{base} {extra}' if extra else base

    def root_args(self):
        b = self.m['boot']
        args = ['--root-part', str(b['root_part']), '--root-fstype', b['root_fstype']]
        if b.get('root_opts'):
            args += ['--root-opts', b['root_opts']]
        return args

    def mount_arg(self):
        """The NoCloud seed mount of the K5 harness, or None for distributions without cloud-init (Bazzite, SteamOS: manifest core_boot.no_seed)."""
        if self.m.get('core_boot', {}).get('no_seed'):
            return None
        return f'1:vfat:{self.seed_path}:ro,nosuid,nodev,noexec,mkdir'

    def assembly_args(self):
        """Root assembly of an immutable distribution (plan 3.15, B14): `lklctl boot --xmount SPEC ... --newroot DIR` from the manifest (core_boot.xmounts, core_boot.newroot)."""
        b = self.m.get('core_boot', {})
        args = []
        for spec in b.get('xmounts', []):
            args += ['--xmount', spec]
        if b.get('newroot'):
            args += ['--newroot', b['newroot']]
        return args

    def init_args(self):
        """(init path, [argv...]) when the manifest overrides PID 1 (core_boot.init / core_boot.init_args), else None."""
        b = self.m.get('core_boot', {})
        if not b.get('init'):
            return None
        return b['init'], list(b.get('init_args') or [b['init']])

    def seed_local(self):
        """The workstation copy of the seed for this distribution (None: the staged K6 seed)."""
        route = self.m.get('network_route')
        if not route:
            return None
        seed = ROOT / 'build/distro' / f'cidata-{self.name}.img'
        seed.parent.mkdir(parents=True, exist_ok=True)
        subprocess.run(['cp', str(ROOT / 'build/k6-seed/cidata.img'), str(seed)], check=True)
        text = subprocess.run(['mtype', '-i', str(seed), '::network-config'], check=True, capture_output=True, text=True).stdout
        assert 'to: default' in text
        tmp = seed.with_suffix('.network-config')
        tmp.write_text(text.replace('to: default', f'to: {route}'))
        subprocess.run(['mcopy', '-o', '-i', str(seed), str(tmp), '::network-config'], check=True)
        tmp.unlink()
        return seed

    def stage(self, slot, host):
        """kvmhost -> slot VM: the raw image (sha verified against kvmhost's and the manifest's) and, where the distribution needs one, its seed."""
        spec = importlib.util.spec_from_file_location('gfx_lkl_up_for_distro', ROOT / 'scripts/gfx/lkl-up.py')
        glu = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(glu)
        ci = glu.ci
        glu.HOST_IMAGE, glu.GUEST_IMAGE = f'{HOST_DIR}/{self.name}.raw', self.root_image
        sha = glu.stage_image(slot, host)
        if sha != self.root_sha256:
            raise SystemExit(f'{self.name}: the host copy sha256 {sha} is not the manifest {self.root_sha256}')
        seed = self.seed_local()
        if seed is not None:
            ssh = ['ssh', '-i', str(ci.default_key()), '-o', 'BatchMode=yes', '-o', 'IdentitiesOnly=yes', '-o', 'StrictHostKeyChecking=no', '-o', 'UserKnownHostsFile=/dev/null',
                   '-o', f'ProxyCommand=ssh -o BatchMode=yes {host} -W %h:%p', '-p', str(ci.mgmt_port(slot)), 'root@127.0.0.1', f'cat > {self.seed_image}']
            with seed.open('rb') as f:
                subprocess.run(ssh, stdin=f, check=True, timeout=300)
        return glu.HOG


def from_env():
    name = os.environ.get('K5_DISTRO')
    return Distro(name) if name else None
