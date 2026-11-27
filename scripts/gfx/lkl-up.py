#!/usr/bin/env python3
"""lkl-up.py: scripts/core-interactive.py `up`/`down` with the graphics image (/root/klkl/gfx/gfx-root.ext4 on kvmhost, built by natvm.sh build) as the guest's root instead of the canonical
4 GiB Ubuntu image.  Everything else (blob, loader, seed, init=systemd, network, --disk-size, --memory-mib) is core-interactive's.

  scripts/gfx/lkl-up.py up   --slot 3 --tier 14 --blob build/core/lkl-core.bin --memory-mib 2048 --disk-size 8G
  scripts/gfx/lkl-up.py down --slot 3 --poweroff-guest --reset-slot
  scripts/gfx/lkl-up.py run  --slot 3 NAMES [OUTDIR]     run workloads.sh NAMES in the guest as `gfx`, copy the results to OUTDIR (default artifacts/gfx-lkl-NAMES)

The image is streamed from kvmhost into the FreeBSD slot VM's lkl-inputs directory and MOVED to the run's private work path (the slot disk could not hold two copies);
its sha256 is pinned in the K6 canonical-image check.  The slot VM is disposable (down --reset-slot discards everything).
"""
import hashlib
import importlib.util
import subprocess
import sys
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
spec = importlib.util.spec_from_file_location('core_interactive', ROOT / 'scripts/core-interactive.py')
ci = importlib.util.module_from_spec(spec)
spec.loader.exec_module(ci)
k6 = ci.k6

HOST_IMAGE = __import__('os').environ.get('GFX_HOST_IMAGE', '/root/klkl/gfx/gfx-root.ext4')     # a frozen copy when the native control VM still has the canonical image attached read-write
GUEST_IMAGE = '/home/builder/lkl-inputs/gfx-root.ext4'


# BOOT of a 2 GiB core can fail with ENOMEM (page_block_alloc) right after the image copy: ~2.7 GB of the 4 GiB VM are INACTIVE clean page-cache pages and the allocator does not
# make the pagedaemon reclaim them (reported to HostOps).  Touching 2600 MiB first makes the pagedaemon do it.  Workaround of this harness only.
HOG = r"""
cat > /tmp/hog.c <<'EOC'
#include <stdlib.h>
#include <string.h>
int main(void){ size_t n=2600ul<<20; char *p=malloc(n); if(!p) return 1; memset(p,1,n); return 0; }
EOC
cc -O1 -o /tmp/hog /tmp/hog.c && /tmp/hog; rm -f /tmp/hog /tmp/hog.c
"""


def kvmhost(cmd, **kw):
    return subprocess.run(['ssh', '-o', 'BatchMode=yes', 'kvmhost', cmd], capture_output=True, text=True, **kw)


def stage_image(slot, host):
    """Stream the image kvmhost -> the FreeBSD slot VM (management ssh through kvmhost) and verify its sha256 against kvmhost's."""
    want = kvmhost(f'sha256sum {HOST_IMAGE}', timeout=600).stdout.split()[0]
    key = ci.default_key()
    ssh = ['ssh', '-i', str(key), '-o', 'BatchMode=yes', '-o', 'IdentitiesOnly=yes', '-o', 'StrictHostKeyChecking=no', '-o', 'UserKnownHostsFile=/dev/null',
           '-o', f'ProxyCommand=ssh -o BatchMode=yes {host} -W %h:%p', '-p', str(ci.mgmt_port(slot)), 'root@127.0.0.1']
    cmd = f"ssh -o BatchMode=yes {host} 'cat {HOST_IMAGE}' | " + ' '.join(map(__import__('shlex').quote, ssh)) + f" '/bin/sh -c \"mkdir -p /home/builder/lkl-inputs && dd of={GUEST_IMAGE} bs=1m conv=sparse 2>/dev/null\"'"
    subprocess.run(cmd, shell=True, check=True, timeout=3600)
    got = ci.management(slot, host, f'sha256 -q {GUEST_IMAGE}', 900).stdout.strip()
    if got != want:
        raise SystemExit(f'staged image sha256 mismatch: {got} != {want}')
    return want


def main():
    argv = sys.argv[1:]
    if argv and argv[0] == 'run':
        return run(argv[1:])
    if argv and argv[0] == 'up':
        slot = int(argv[argv.index('--slot') + 1])
        host = argv[argv.index('--host') + 1] if '--host' in argv else 'kvmhost'
        original = ci.prepare_script

        def prepare(args, names, blob_sha256):
            sha = stage_image(slot, host)
            k6.CANONICAL, k6.IMAGE_SHA256 = GUEST_IMAGE, sha
            script = original(args, names, blob_sha256)
            script = script.replace(f"cp {GUEST_IMAGE} ", f"mv {GUEST_IMAGE} ")      # one copy on the slot disk
            return script + HOG       # see HOG
        ci.prepare_script = prepare
    return ci.main(argv)


def run(argv):
    import argparse
    p = argparse.ArgumentParser()
    p.add_argument('--slot', type=int, required=True)
    p.add_argument('--host', default='kvmhost')
    p.add_argument('names')
    p.add_argument('outdir', nargs='?')
    a = p.parse_args(argv)
    ssh_port = ci.mgmt_port(a.slot) + 2
    key = ci.default_key()
    od = Path(a.outdir or f'artifacts/gfx-lkl-{a.names}')
    od.mkdir(parents=True, exist_ok=True)
    def guest(remote, **kw):
        return subprocess.run(ci.guest_ssh_argv(argparse.Namespace(host=a.host, ssh_port=ssh_port), key, remote), **kw)
    script = (HERE / __import__('os').environ.get('GFX_SCRIPT', 'workloads.sh')).read_text()
    guest('cat > /tmp/gfx-workloads.sh && chmod 755 /tmp/gfx-workloads.sh', input=script, text=True, check=True)
    guest('cat > /tmp/gfx-webgl.html && chmod 644 /tmp/gfx-webgl.html', input=(HERE / 'webgl.html').read_text(), text=True, check=True)
    guest('cat > /tmp/gfx-env', input=(__import__('os').environ.get('GFX_ENV') or ':') + '\n', text=True, check=True)
    ru = '' if __import__('os').environ.get('GFX_USER', 'gfx') == '' else 'runuser -u ' + __import__('os').environ.get('GFX_USER', 'gfx') + ' --'
    launch = f'sudo rm -rf /tmp/gfx-out; sudo mkdir -p /tmp/gfx-out && sudo chown gfx /tmp/gfx-out; sudo sh -c \'cd /home/gfx && exec {ru} /tmp/gfx-workloads.sh {a.names} /tmp/gfx-out\'; echo workloads_rc=$?'
    guest('cat > /tmp/gfx-launch.sh', input=launch + '\n', text=True, check=True)
    # detached: a dropped ssh session must not kill a multi-hour run; poll until the done marker appears (transport errors just retry)
    guest('rm -f /tmp/gfx-run.done /tmp/gfx-run.log; nohup sh -c "bash /tmp/gfx-launch.sh > /tmp/gfx-run.log 2>&1; touch /tmp/gfx-run.done" > /dev/null 2>&1 < /dev/null &', check=True)
    while guest('test -f /tmp/gfx-run.done', capture_output=True).returncode != 0:
        time.sleep(30)
    r = guest('cat /tmp/gfx-run.log', capture_output=True, text=True)
    print(r.stdout[-2000:], r.stderr[-500:])
    while True:
        t = guest('sudo tar -C /tmp -cf - gfx-out', capture_output=True)
        if t.returncode == 0:
            break
        time.sleep(30)
    subprocess.run(['tar', '-C', str(od), '-xf', '-'], input=t.stdout, check=True)
    return r.returncode


if __name__ == '__main__':
    sys.exit(main())
