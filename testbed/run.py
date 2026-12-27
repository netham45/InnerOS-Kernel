#!/usr/bin/env python3
"""InnerOS memory test bed: the console's memory arrangement on kvmhost, old build against new.

    testbed/run.py old [--scenario s1 --scenario s2 ...]     # `git archive` of the commits in testbed/archives/*-old.rev
    testbed/run.py new [...]                                  # the working trees of ~/lkl-freebsd and ~/ps5_wayland (or $TB_FRONTEND), now
    testbed/run.py evaluate testbed/artifacts/old/s1-...      # recompute one verdict from saved evidence
    testbed/run.py down                                       # reset the slot VM
    testbed/run.py vm 'COMMAND' | guest 'COMMAND'             # a shell command in the slot VM (root) / the running guest

What runs: a FreeBSD 14 slot VM (scripts/kvm-kmod.py, slot 1, 12 GiB), the side's core test blob with its guest kernel
(built on kvmhost by `make core-blob PRIVATE=tb-SIDE LKL_CORE_TEST=1`), the canonical Ubuntu image with the canonical
seed (a golden copy with the test packages, made once), gpud's native host build (--virgl-gl: virgl -> Zink -> lavapipe,
Venus on lavapipe) as scripts/core-venus-dri3.py runs it, and a Vulkan layer under gpud (layer/tb_pool_layer.c) that
stands for the console's direct pool: host allocations (not host-pointer imports of guest pages) stop at
pool_total - guest_donation. Everything is the console's size halved: pool_total 5856 MiB.

Scenarios (local://memory-design.md 5.1, profiling review 1.0/H0). `old` uses the fixed split each one comes from;
`new` has no split: the guest gets pool_total minus the host's minimum (368 MiB), the layer caps the host at that minimum.
  s1  GPU allocations fail while guest memory is free  (R1, 26,914 s: 10 GiB guest, 512 MiB VRAM)
  s2  the guest swaps beside idle GPU memory           (R2, 27,273 s: 6 GiB guest, 4.6 GiB VRAM)
  s3  desktop GL programs lose their graphics under a filled pool (pf282 728 s: 3 GiB guest)
  acceptance  A1 GPU allocations come from guest memory with no host waits, A2 memory flows back on free,
              A3 GL renders pixel-correct (uploads, window and texture read-backs), A4 a killed process returns everything
  threads     2,500 threads at once, twice: the stacks their system calls run on are guest memory while they exist, and come back when they end
  load        a game's loading time: disk, shaders, uploads and its own work, each alone and all at once, on the console's disk model. The limits are
              the same program beside the core on the same machine and driver, and for the disk its 64 KiB blocks one after the other
  modeswitch  the screen stays black after a mode change (pf295 20,532 s): a compositor that draws through one offscreen texture, as
              KWin does with its zoom effect, changes modes while programs make, share and free many buffers
Evidence goes to testbed/artifacts/SIDE/SCENARIO-STAMP/ (guest/, host/, verdict.json); summary.json per side.
"""
import argparse
import gzip
import io
import json
import os
import re
import shlex
import subprocess
import sys
import tarfile
import time
from pathlib import Path

TESTBED = Path(__file__).resolve().parent
ROOT = TESTBED.parent
FRONTEND = Path(os.environ.get('TB_FRONTEND') or Path.home() / 'ps5_wayland')
HOST = 'kvmhost'
KVM = '/root/testbed'
VM_TB = '/home/builder/tb'
SLOT = 1
KTRACE_GPUD = ''   # '1': boot.sh traces gpud's system calls (--ktrace-gpud)
PROFILE = 'profiled'    # --profile: the core's build profile
MGMT_PORT = 2300 + SLOT * 10
GUEST_PORT = MGMT_PORT + 2
VM_MEM_MIB = int(os.environ.get('TB_VM_MEM_MIB') or 10240)     # smaller on a smaller machine (the CI job)
VM_SMP = int(os.environ.get('TB_VM_SMP') or 6)
HOST_KEY = '/root/klkl/id_ed25519'          # the harness key on kvmhost (same key as the workstation's)

POOL_TOTAL_MIB = int(os.environ.get('TB_POOL_MIB') or 11712 // 2)      # the console's direct pool, halved
HOST_MIN_MIB = 736 // 2                     # compositor + display (224) and gpud heap + stacks (512), halved
# old: the guest donation of the console session each scenario comes from, halved (R1 26,914 s 10 GiB; R2 27,273 s 6 GiB; pf282/pf276 3 GiB;
# BL4 6 GiB; pf286 6 GiB); acceptance runs the no-split sizing on both sides.
OLD_GUEST_MIB = {'s1': 5120, 's2': 3072, 's3': 1536, 'r3': 1536, 'r4': 1536, 'r5': 3072, 'r6': 3072, 'r7': 3072, 'r8': 3072, 'oom': 3072, 'zink': 3072,
                 'readback': 3072, 'killwait': 3072, 'modeswitch': 3072, 'vkwindow': 3072, 'threads': 3072, 'load': 3072, 'acceptance': POOL_TOTAL_MIB - HOST_MIN_MIB}
SCENARIOS = ('s1', 's2', 's3', 'acceptance', 'r3', 'r4', 'r5', 'r6', 'r7', 'r8', 'oom', 'zink', 'readback', 'killwait', 'modeswitch', 'vkwindow', 'threads', 'load')
SCENARIO_SECONDS = {'r7': 600, 'oom': 900, 'modeswitch': 1300}            # longest a scenario may run before it counts as hung (default 1500 s)
SCANOUT = {'modeswitch': '3840x2160'}     # the guest gets a display of this size
# tb-modeswitch's HELD_W x HELD_H texture: the layer never lets go of it (TB_HOLD=0 in the environment: it does, like any other)
HOLD_BYTES = {'modeswitch': 1024 * 704 * 4} if os.environ.get('TB_HOLD') != '0' else {}
CMDLINE_EXTRA = {'r4': 'blk_bfs=1', 'load': 'blk_bfs=1 blk_bfs_map_shift=33'}       # the console's disk: 64 KiB blocks through one serial stage (core/dev/dev_blk_model.inc)
# Sony holds block maps of 2 GiB per file. The console's disk is 16 files or more, so a game's data has its maps; here it is one file, which gets them all (map_shift).
LOAD_THREADS, LOAD_MIB, LOAD_PIPELINES = 4, 768, 600       # tb-load.c
BLOCK_US = 300                            # what the disk model takes for a 64 KiB block (blk_bfs_block_us in core/dev/dev_blk_model.inc)

sys.path.insert(0, str(ROOT / 'scripts/kvm-kmod'))
from vm_key import resolve_ssh_key  # noqa: E402

KEY = str(resolve_ssh_key(ROOT))
SSH_OPTS = ['-i', KEY, '-o', 'BatchMode=yes', '-o', 'IdentitiesOnly=yes', '-o', 'StrictHostKeyChecking=no',
            '-o', 'UserKnownHostsFile=/dev/null', '-o', 'LogLevel=ERROR', '-o', 'ConnectTimeout=20',
            '-o', 'ServerAliveInterval=15', '-o', 'ServerAliveCountMax=8']
VM_SSH = ['ssh', *SSH_OPTS, '-o', f'ProxyCommand=ssh -o BatchMode=yes {HOST} -W %h:%p', '-p', str(MGMT_PORT), 'root@127.0.0.1']
GUEST_SSH = ['ssh', *SSH_OPTS, '-o', f'ProxyCommand=ssh -o BatchMode=yes {HOST} -W %h:%p', '-p', str(GUEST_PORT), 'ubuntu@127.0.0.1']
HOST_TO_VM = (f"ssh -i {HOST_KEY} -p {MGMT_PORT} -o BatchMode=yes -o StrictHostKeyChecking=no "
              f"-o UserKnownHostsFile=/dev/null -o LogLevel=ERROR")


def log(*parts):
    print(time.strftime('%H:%M:%S'), *parts, flush=True)


def run(argv, timeout=600, input=None, check=True):
    r = subprocess.run(argv, input=input, capture_output=True, text=isinstance(input, str) or input is None, timeout=timeout)
    if check and r.returncode:
        out = r.stdout if isinstance(r.stdout, str) else r.stdout.decode(errors='replace')
        err = r.stderr if isinstance(r.stderr, str) else r.stderr.decode(errors='replace')
        raise SystemExit(f'FAILED ({r.returncode}): {shlex.join(argv)[:300]}\n{out[-3000:]}\n{err[-3000:]}')
    return r


def kvm(command, timeout=600, check=True):
    return run(['ssh', '-o', 'BatchMode=yes', HOST, command], timeout=timeout, check=check)


def vm(command, timeout=600, check=True, input=None):
    return run([*VM_SSH, '/bin/sh -c ' + shlex.quote(command)], timeout=timeout, check=check, input=input)


def guest(command, timeout=600, check=True, input=None):
    return run([*GUEST_SSH, command], timeout=timeout, check=check, input=input)


def sizes(side, scenario):
    """(guest RAM MiB, host pool cap MiB)."""
    guest_mib = OLD_GUEST_MIB[scenario] if side == 'old' else POOL_TOTAL_MIB - HOST_MIN_MIB
    return guest_mib, POOL_TOTAL_MIB - guest_mib


# ---- sources and builds (kvmhost) -------------------------------------------------------------------------------

def prepare_sources(side, out):
    tree = f'{KVM}/{side}'
    if side == 'old':
        archives = TESTBED / 'archives'
        revs = {name: (archives / f'{name}-old.rev').read_text().strip() for name in ('lkl-freebsd', 'ps5_wayland')}
        ready = kvm(f'cat {tree}/.ready 2>/dev/null', check=False).stdout.strip()
        expected = f"{revs['lkl-freebsd']} {revs['ps5_wayland']}"
        if ready != expected:
            kvm(f'rm -rf {tree} && mkdir -p {tree}/lkl-freebsd {tree}/ps5_wayland')
            for name, repo in (('lkl-freebsd', ROOT), ('ps5_wayland', FRONTEND)):
                # `git archive` of the recorded commit, streamed straight into the kvmhost tree.
                with subprocess.Popen(['git', '-C', str(repo), 'archive', revs[name]], stdout=subprocess.PIPE) as archive:
                    run(['ssh', '-o', 'BatchMode=yes', HOST, f'tar -xf - -C {tree}/{name}'], input=archive.stdout.read(), timeout=600)
                    if archive.wait():
                        raise SystemExit(f'git archive {revs[name]} of {repo} failed')
            # The private core builder records provenance from git: one commit holding exactly the archive.
            kvm(f'cd {tree}/lkl-freebsd && git init -q && git add -A && '
                f"git -c user.name=testbed -c user.email=testbed@localhost commit -q -m 'old: {revs['lkl-freebsd']}' && "
                f"echo '{expected}' > {tree}/.ready")
        (out / 'sources.txt').write_text(f'old: git archive of lkl-freebsd {revs["lkl-freebsd"]} and ps5_wayland {revs["ps5_wayland"]}\n')
        return
    heads = []
    for repo in (ROOT, FRONTEND):
        head = run(['git', '-C', str(repo), 'rev-parse', 'HEAD']).stdout.strip()
        dirty = run(['git', '-C', str(repo), 'status', '--porcelain', '--untracked-files=no']).stdout
        heads.append(f'{repo.name} HEAD {head}, {len(dirty.splitlines())} modified tracked files:\n{dirty}')
    (out / 'sources.txt').write_text('new: working trees\n' + '\n'.join(heads))
    kvm(f'rm -rf {tree} && mkdir -p {tree}/lkl-freebsd {tree}/ps5_wayland')
    # Exactly the working trees: tracked files as they are now plus new files git does not ignore.
    for repo, dest, scopes in ((ROOT, 'lkl-freebsd', []), (FRONTEND, 'ps5_wayland', ['gpu-server', 'deps', 'common'])):
        listed = run(['git', '-C', str(repo), 'ls-files', '-co', '--exclude-standard', '-z', '--', *scopes]).stdout.split('\0')
        files = [f for f in listed if f and not f.startswith(('testbed/', '.omp/')) and (repo / f).is_file()]
        run(['rsync', '-a', '--from0', '--files-from=-', f'{repo}/', f'{HOST}:{tree}/{dest}/'], input='\0'.join(files), timeout=1200)
    kvm(f'cd {tree}/lkl-freebsd && rm -rf .git && git init -q && git add -A && '
        f"git -c user.name=testbed -c user.email=testbed@localhost commit -q -m 'new: working tree {time.strftime('%Y%m%dT%H%M%S')}'")


def build_blob(side, out):
    tree = f'{KVM}/{side}/lkl-freebsd'
    blob = f'{tree}/build/tb-{side}/lkl-core.bin'
    if side == 'old' and kvm(f'test -f {blob}', check=False).returncode == 0:
        log('old blob already built')
    else:
        log(f'building the {side} core test blob on kvmhost')
        # The core takes the console's options (core/include/lkl_target.h) except two this bed cannot run: its gpud is the host build, which maps no guest
        # pages (RESOURCE_ATTACH_RUNS is compiled into the PS5 build only), and it has no presenter to export a scanout image to.
        r = kvm(f"cd {tree} && CORE_CFLAGS_EXTRA='-DLKL_GPU_STAGING=1 -DLKL_GPU_ZC_PRESENT=0' make core-blob PRIVATE=tb-{side} LKL_CORE_TEST=1 CORE_SMP=1 CORE_JOBS=12 INNEROS_PROFILE={PROFILE} "
                f'CORE_LKL_SOURCE={KVM}/src/lkl.git > {KVM}/{side}-blob-build.log 2>&1; echo EXIT=$?; grep -m 20 -E "error:|undefined reference|will not fit" {KVM}/{side}-blob-build.log; tail -5 {KVM}/{side}-blob-build.log',
                timeout=3600)
        (out / 'blob-build.txt').write_text(r.stdout)
        if 'EXIT=0' not in r.stdout:
            raise SystemExit(f'{side} blob build failed:\n{r.stdout[-3000:]}')
    sha = kvm(f'sha256sum {blob}').stdout.split()[0]
    log(f'{side} blob {sha}')
    return sha


# ---- the slot VM ----------------------------------------------------------------------------------------------------

def harness(*argv, timeout=900):
    r = run([sys.executable, str(ROOT / 'scripts/kvm-kmod.py'), argv[0], '--slot', str(SLOT), *argv[1:]], timeout=timeout, check=False)
    last = [line for line in r.stdout.splitlines() if line.startswith('{')][-1:]
    if r.returncode:
        raise SystemExit(f'kvm-kmod {argv[0]} failed: {(last[0] if last else r.stderr)[-2000:]}')
    return r


def vm_up(packages=True):
    harness('up', '--tier', '14', '--mem-mib', str(VM_MEM_MIB), '--smp', str(VM_SMP), '--forward', f'{GUEST_PORT}:22', '--timeout', '300')
    if vm('test -f /home/builder/lkl-inputs/rootfs.base.ext4 && test -x /usr/local/bin/meson', check=False).returncode:
        inputs = os.environ.get('TB_INPUTS')   # a folder with rootfs.base.ext4 and cidata.img, instead of the host's shared pinned ones
        if inputs:
            vm('mkdir -p /home/builder/lkl-inputs')
            run(['rsync', '-aS', '-e', shlex.join(VM_SSH[:-1]), f'{inputs}/', 'root@127.0.0.1:/home/builder/lkl-inputs/'], timeout=900)
        else:
            harness('stage-inputs', '--timeout', '900')
        if not packages:
            return
        vm('env ASSUME_ALWAYS_YES=yes pkg install -y ca_root_nss meson ninja pkgconf python3 py312-pyyaml vulkan-headers '
           'vulkan-loader libdrm libepoxy libepoll-shim mesa-libs mesa-dri git gmake', timeout=1800)


def vm_stage(side, out, build=True):
    tree = f'{KVM}/{side}'
    dest = f'{VM_TB}/{side}'
    vm(f'mkdir -p {dest}/lkl-freebsd {dest}/ps5_wayland {VM_TB}/testbed {VM_TB}/runs')
    run(['rsync', '-a', '--delete', '--exclude=__pycache__', '-e', shlex.join(VM_SSH[:-1]),
         f'{TESTBED}/layer', f'{TESTBED}/vm', f'{TESTBED}/guest', f'root@127.0.0.1:{VM_TB}/testbed/'], timeout=300)
    if not build:
        return
    keep = (f"--exclude=/.git/ --include=/build/ --include=/build/tb-{side}/ --include=/build/tb-{side}/lkl-core.bin "
            f"--include=/build/tb-{side}/lkl-core.elf --include='/build/tb-{side}/bundle/***' --exclude='/build/**'")
    kvm(f"rsync -a --delete {keep} -e '{HOST_TO_VM}' {tree}/lkl-freebsd/ root@127.0.0.1:{dest}/lkl-freebsd/", timeout=1200)
    kvm(f"rsync -a --delete --exclude=/build/ --exclude=/.cache/ -e '{HOST_TO_VM}' {tree}/ps5_wayland/ root@127.0.0.1:{dest}/ps5_wayland/",
        timeout=1200)
    log(f'building the {side} native side in the VM (loader, lklctl, gpud, pool layer{", Mesa" if side == "new" else ""})')
    r = vm(f'sh {VM_TB}/testbed/vm/build.sh {side} > {dest}/build.log 2>&1; echo EXIT=$?; tail -3 {dest}/build.log', timeout=7200)
    run(['rsync', '-a', '-e', shlex.join(VM_SSH[:-1]), f'root@127.0.0.1:{dest}/build.log', str(out / 'vm-build.log')])
    if 'EXIT=0' not in r.stdout:
        raise SystemExit(f'{side} VM build failed:\n{r.stdout[-3000:]}')


def wait_guest(deadline_s=900):
    end = time.monotonic() + deadline_s
    while time.monotonic() < end:
        if guest('true', timeout=60, check=False).returncode == 0:
            return
        time.sleep(5)
    raise SystemExit('guest ssh never answered')


def push_guest_sources():
    data = io.BytesIO()
    with tarfile.open(fileobj=data, mode='w') as tar:
        for path in (*sorted((TESTBED / 'guest').iterdir()), ROOT / 'fixtures/threads_many.c'):
            tar.add(path, arcname=path.name)
    guest('sudo -n mkdir -p /opt/tb/src && sudo -n tar -xf - -C /opt/tb/src', input=data.getvalue())


def boot(side, run_dir, ram, cap, image, grow=None, cmdline='', name=''):
    log(f'boot {side}: guest {ram} MiB, host pool cap {cap} MiB{", " + cmdline if cmdline else ""}')
    scanout = SCANOUT.get(name, '')
    r = vm(f'TB_GPUD_KTRACE={KTRACE_GPUD} TB_CMDLINE_EXTRA={shlex.quote(cmdline)} TB_SCANOUT={scanout} TB_HOLD_BYTES={HOLD_BYTES.get(name, "")} sh {VM_TB}/testbed/vm/boot.sh {side} {run_dir} {ram} {cap} {POOL_TOTAL_MIB} {image} '
           f'{grow or ""}', timeout=900)
    if 'BOOT_STATUS=0' not in r.stdout:
        halt(side, run_dir)
        raise SystemExit(f'boot failed: {r.stdout[-3000:]}')
    wait_guest()


def halt(side, run_dir, keep_root=False):
    out = vm(f'sh {VM_TB}/testbed/vm/halt.sh {side} {run_dir} {"keep-root" if keep_root else ""}', timeout=600, check=False).stdout
    if vm('kldstat -q -n lkl_loader', check=False).returncode == 0:
        # the core could not be stopped (it is the subject under test): only a reboot of the FreeBSD VM frees the module for the next run
        log(f'{side}: the core module could not be unloaded after {run_dir}; rebooting the VM')
        vm('shutdown -r now', check=False)
        time.sleep(30)
        end = time.monotonic() + 600
        while True:
            try:
                if vm('kldstat -q -n lkl_loader || echo free', check=False, timeout=60).stdout.strip() == 'free':
                    break
            except subprocess.TimeoutExpired:
                pass
            if time.monotonic() > end:
                raise SystemExit('the VM did not come back after the reboot')
            time.sleep(10)
        out += 'VM_REBOOTED=1\n'
    return out


def golden(side):
    if vm(f'test -f {VM_TB}/golden.ext4', check=False).returncode == 0:
        return
    run_dir = f'{VM_TB}/runs/golden-{time.strftime("%Y%m%dT%H%M%S")}'
    log('making the golden guest image (canonical Ubuntu + test packages)')
    boot(side, run_dir, 3072, 4096, '/home/builder/lkl-inputs/rootfs.base.ext4', grow=8 << 30)
    push_guest_sources()
    r = guest('sh /opt/tb/src/setup.sh', timeout=3600, check=False)
    print(r.stdout[-2000:], r.stderr[-2000:])
    halt(side, run_dir, keep_root=True)
    if 'SETUP_OK' not in r.stdout:
        raise SystemExit('golden image setup failed')
    vm(f'mv {run_dir}/root.ext4 {VM_TB}/golden.ext4')


def load_limits(side):
    """tb-load in the FreeBSD VM itself, on gpud's Vulkan driver, before a core is there: what the parts cost without our layers."""
    mesa = f'{VM_TB}/{side}/mesa/install' if side == 'new' else '/usr/local'
    r = vm(f'cd {VM_TB} && cc -O2 -I/usr/local/include -o tb-load testbed/guest/tb-load.c -L/usr/local/lib -lvulkan -lpthread && '
           f'export LD_LIBRARY_PATH={mesa}/lib VK_DRIVER_FILES={mesa}/share/vulkan/icd.d/lvp_icd.x86_64.json MESA_SHADER_CACHE_DISABLE=true && '
           f'for part in cpu uploads shaders; do ./tb-load $part . llvmpipe {LOAD_THREADS} {LOAD_MIB} {LOAD_PIPELINES} $(date +%s) || exit 1; done', timeout=900)
    return r.stdout


def scenario(side, name, side_dir):
    ram, cap = sizes(side, name)
    stamp = time.strftime('%Y%m%dT%H%M%S')
    out = side_dir / f'{name}-{stamp}'
    (out / 'guest').mkdir(parents=True)
    run_dir = f'{VM_TB}/runs/{side}-{name}-{stamp}'
    (out / 'parameters.json').write_text(json.dumps({'side': side, 'scenario': name, 'guest_mib': ram, 'host_pool_cap_mib': cap,
                                                     'pool_total_mib': POOL_TOTAL_MIB, 'host_min_mib': HOST_MIN_MIB,
                                                     'vm_mem_mib': VM_MEM_MIB}, indent=1))
    if name == 'load':
        (out / 'limits.jsonl').write_text(load_limits(side))
    boot(side, run_dir, ram, cap, f'{VM_TB}/golden.ext4', cmdline=CMDLINE_EXTRA.get(name, ''), name=name)
    if name == 'r4':
        # The VM's free memory held in its page daemon's band, as domain 0 is on the console under load.
        vm(f'daemon -f -p /var/run/tb/wire.pid {VM_TB}/{side}/layer/tb-wire {run_dir}/wire.log')
    try:
        push_guest_sources()
        guest('cd /opt/tb/src && sudo -n cc -O2 -Wall -Wextra -Werror -o /opt/tb/tb-vkalloc tb-vkalloc.c -lvulkan && '
              'sudo -n cc -O2 -Wall -Wextra -Werror -o /opt/tb/tb-gl tb-gl.c -lGL -lX11 && '
              'sudo -n cc -O2 -Wall -Wextra -Werror -o /opt/tb/tb-hog tb-hog.c && '
              'sudo -n cc -O2 -Wall -Wextra -Werror -o /opt/tb/tb-vkwsi tb-vkwsi.c -lvulkan -lX11 && '
              'sudo -n cc -O2 -Wall -Wextra -Werror -o /opt/tb/tb-gk-blob tb-gk-blob.c && '
              'sudo -n cc -O2 -Wall -Wextra -Werror -o /opt/tb/tb-gk-kill tb-gk-kill.c && '
              'sudo -n cc -O2 -Wall -Wextra -Werror -o /opt/tb/tb-winlat tb-winlat.c -lGL -lX11 && '
              'sudo -n cc -O2 -Wall -Wextra -Werror -o /opt/tb/tb-vkchurn tb-vkchurn.c -lvulkan -lpthread -lm && '
              'sudo -n cc -O2 -Wall -Wextra -Werror -o /opt/tb/tb-diskread tb-diskread.c && '
              'sudo -n cc -O2 -Wall -Wextra -Werror -o /opt/tb/threads_many threads_many.c -lpthread && '
              'sudo -n cc -O2 -Wall -Wextra -Werror -o /opt/tb/tb-glstream tb-glstream.c -lGL -lX11')
        if name == 'load':
            guest('cd /opt/tb/src && sudo -n cc -O2 -Wall -Wextra -Werror -o /opt/tb/tb-load tb-load.c -lvulkan -lpthread')
        if name == 'modeswitch':
            guest('dpkg -s libgbm-dev libegl-dev libgles-dev libdrm-dev >/dev/null 2>&1 || { sudo -n apt-get update && '
                  'sudo -n env DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends libgbm-dev libegl-dev libgles-dev '
                  'libdrm-dev; } && cd /opt/tb/src && sudo -n cc -O2 -Wall -Wextra -Werror -I/usr/include/libdrm -o /opt/tb/tb-modeswitch '
                  'tb-modeswitch.c -lgbm -lEGL -lGLESv2 -ldrm', timeout=1200)
        log(f'{side} {name}: running')
        game_mib = cap - 192 if side == 'old' else 16384
        command = [*GUEST_SSH, f'rm -rf ~/tb-run && TB_GAME_MIB={game_mib} TB_LOAD="{LOAD_THREADS} {LOAD_MIB} {LOAD_PIPELINES}" bash /opt/tb/src/scenario.sh {name} ~/tb-run']
        with subprocess.Popen(command, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True) as proc:
            started = time.monotonic()
            gpud_killed = False
            a4_stacks = not (KTRACE_GPUD and name == 'acceptance')
            last_wedge_check = 0
            limit = SCENARIO_SECONDS.get(name, 1500)
            while proc.poll() is None and time.monotonic() - started < limit:
                time.sleep(2)
                if time.monotonic() - last_wedge_check >= 20:
                    # A virtio-gpu control queue with requests unanswered, or a GPU sync the core still waits on, for 60 s: every GPU
                    # client is hung, the run is over.
                    last_wedge_check = time.monotonic()
                    line = vm(f"grep -E 'vq dev=16/|gpu sync wait still pending' {run_dir}/core-ring.log | tail -1", check=False, timeout=60).stdout
                    stuck = re.search(r'(?:stuck|waited)_ms=(\d+)', line)
                    if stuck and int(stuck.group(1)) >= 60000:
                        (out / 'scenario-timeout').write_text(f'virtio-gpu wedged: {line.strip()}\n')
                        proc.kill()
                        proc.wait()
                        break
                if not a4_stacks and '"a4"' in guest('cat ~/tb-run/events.jsonl', check=False, timeout=60).stdout:
                    # gpud's kernel and user stacks about 1 s after A4's kill, while the unmaps may still be trickling
                    deadline = time.monotonic() + 120
                    while '"a4-kill"' not in guest('cat ~/tb-run/events.jsonl', check=False, timeout=60).stdout and time.monotonic() < deadline:
                        pass
                    time.sleep(1)
                    r = vm(f'p=$(cat /var/run/tb/gpud.pid); date +%s.%N; procstat -kk $p; lldb -p $p -b -o "thread backtrace all"',
                           check=False, timeout=300)
                    (out / 'a4-gpud-stacks.txt').write_text(r.stdout + r.stderr)
                    a4_stacks = True
                if name == 'r7' and gpud_killed and '"session-end"' in guest('cat ~/tb-run/events.jsonl', check=False, timeout=60).stdout:
                    # the session ends with GPU memory held and the desktop running: their inherited ssh descriptors keep the command
                    # open, so the scenario's end is its last event
                    time.sleep(5)
                    proc.kill()
                    proc.wait()
                    break
                if name == 'killwait':
                    # tb-gk-kill asks for the render server to be stopped and resumed (SIGSTOP / SIGCONT), and waits for the acknowledgement
                    asked = guest('ls ~/tb-run', check=False, timeout=60).stdout.split()
                    for want, sig, ack in (('stop-gpud', 'STOP', 'gpud-stopped'), ('cont-gpud', 'CONT', 'gpud-continued')):
                        if want in asked and ack not in asked:
                            vm(f'pkill -{sig} -f gpud-host', check=False)
                            guest(f'touch ~/tb-run/{ack}', check=False, timeout=60)
                if name == 'r7' and not gpud_killed and '"kill-gpud"' in guest('cat ~/tb-run/events.jsonl', check=False, timeout=60).stdout:
                    # the GPU server dies while the guest holds GPU memory (R7)
                    r = vm('pkill -9 -f gpud-host; sleep 1; pgrep -f gpud-host; date +%s.%N', check=False)
                    (out / 'gpud-killed.txt').write_text(r.stdout)
                    guest('touch ~/tb-run/gpud-killed', check=False, timeout=60)
                    gpud_killed = True
            if proc.poll() is None:
                proc.kill()
                (out / 'scenario-timeout').write_text(f'the guest scenario did not finish in {limit} s\n')
            proc.wait()
            output = proc.stdout.read()
            (out / 'guest' / 'scenario-output.txt').write_text(f'rc={proc.returncode}\n{output}')
        try:
            data = run([*GUEST_SSH, 'timeout 60 tar -C ~/tb-run -cf - .'], input=b'', check=False, timeout=120).stdout
        except subprocess.TimeoutExpired:
            data = b''
        if data:
            with tarfile.open(fileobj=io.BytesIO(data)) as tar:
                tar.extractall(out / 'guest', filter='data')
    finally:
        if name == 'r4':
            vm('pkill -f testbed/vm/tb-wire; pkill -f layer/tb-wire', check=False)
        if name == 'killwait':
            vm('pkill -CONT -f gpud-host', check=False)
        (out / 'halt.txt').write_text(halt(side, run_dir))
        if KTRACE_GPUD:
            # gpud's unmaps with their returns, and every reply it wrote (first 16 bytes: the command answered and its status),
            # absolute times (the guest's samples use the same clock)
            vm(f"kdump -T -H -f {run_dir}/gpud.ktrace | awk '/CALL  munmap|RET   munmap/ {{ print; next }} "
               f"/GIO   fd [0-9]+ wrote/ {{ print; keep = 1; next }} keep {{ print; keep = 0 }}' > {run_dir}/gpud-munmap.txt", check=False, timeout=900)
            t_kill = event_time(jsonl(out / 'guest' / 'events.jsonl'), 'a4-kill')
            if t_kill:
                # everything gpud did from just before A4's kill to 10 s after it (records without a time belong to the last one)
                vm(f"kdump -T -H -f {run_dir}/gpud.ktrace | awk -v a={t_kill - 0.2:.6f} -v b={t_kill + 10:.6f} "
                   f"'{{ for (i = 1; i <= NF; i++) if ($i ~ /^17[0-9]+\\.[0-9]+$/) {{ t = $i + 0; break }} }} t >= a && t <= b' "
                   f"> {run_dir}/gpud-a4-window.txt", check=False, timeout=900)
            vm(f'rm -f {run_dir}/gpud.ktrace', check=False)
        run(['rsync', '-a', '--exclude=*.ext4', '--exclude=*.img', '--exclude=*.ktrace', '-e', shlex.join(VM_SSH[:-1]),
             f'root@127.0.0.1:{run_dir}/', str(out / 'host')], check=False)
        for path in (out / 'host').glob('*'):
            if path.suffix in ('.log', '.txt') and path.stat().st_size > 4 << 20:
                # large logs and traces are kept compressed in the evidence
                path.with_name(path.name + '.gz').write_bytes(gzip.compress(path.read_bytes(), 6))
                path.unlink()
    verdict = evaluate(out)
    log(f'{side} {name}: {verdict["summary"]}')
    return verdict


# ---- evidence -------------------------------------------------------------------------------------------------------

def jsonl_text(text):
    rows = []
    for line in text.splitlines():
        if line.startswith('{'):
            try:
                rows.append(json.loads(line))
            except json.JSONDecodeError:
                pass
    return rows


def jsonl(path):
    return jsonl_text(path.read_text(errors='replace')) if path.exists() else []


def guest_samples(path):
    rows = []
    if path.exists():
        lines = path.read_text().splitlines()
        header = lines[0].split('\t')
        for line in lines[1:]:
            fields = line.split('\t')
            if len(fields) == len(header) and all(fields):
                rows.append({k: float(v) for k, v in zip(header, fields)})
    return rows


def at(rows, t, key='t'):
    """The last sample at or before t (the first one if none)."""
    best = None
    for row in rows:
        if row[key] <= t:
            best = row
    return best or (rows[0] if rows else None)


def event_time(events, name):
    return next((e['t'] for e in events if e['event'] == name), None)


def gl_results(guest_dir, prefix):
    results = {}
    for path in sorted(guest_dir.glob(f'gl-{prefix}*.jsonl')):
        name = path.stem[3:]
        rows = jsonl(path)
        done = next((r for r in rows if r['event'] == 'done'), None)
        exit_file = guest_dir / f'gl-{name}.exit'
        code = int(exit_file.read_text().strip()) if exit_file.exists() else None
        fatal = [r for r in rows if r['event'] in ('fatal', 'x_io_error', 'reset')]
        start = next((r for r in rows if r['event'] == 'start'), None)
        progress = [r for r in rows if r['event'] in ('progress', 'done')]
        clean = bool(done) and code == 0 and not fatal and not any(
            done[k] for k in ('gl_errors', 'x_errors', 'resets', 'bad_pixels', 'oom')) and done['iterations'] > 0
        results[name] = {'clean': clean, 'exit': code, 'start': start, 'done': done, 'fatal': fatal,
                         'stale_frames': (done or {}).get('stale_frames', 0),
                         'first_problem': next((r for r in progress if r['gl_errors'] or r['bad_pixels'] or r['x_errors']), None),
                         'progress': progress}
    return results


def clean_until(result, t):
    """No error and no bad pixel in any report up to time t."""
    return all(not (r['gl_errors'] or r['bad_pixels'] or r['x_errors']) for r in result['progress'] if r['t'] <= t)


def mib(kb):
    return round(kb / 1024, 1)


def evaluate(out):
    out = Path(out)
    params = json.loads((out / 'parameters.json').read_text())
    side, name = params['side'], params['scenario']
    g = out / 'guest'
    events = jsonl(g / 'events.jsonl')
    samples = guest_samples(g / 'guest-samples.tsv')
    host = [r for r in jsonl(out / 'host' / 'host-samples.jsonl') if 'used' in r]
    # large logs are kept compressed in the evidence
    gpud_log, gpud_log_gz = out / 'host' / 'gpud.log', out / 'host' / 'gpud.log.gz'
    gpud_text = gpud_log.read_text(errors='replace') if gpud_log.exists() else \
        gzip.decompress(gpud_log_gz.read_bytes()).decode(errors='replace') if gpud_log_gz.exists() else ''
    refusal_rows = [{'t': float(m[2]), 'bytes_mib': int(m[1]) >> 20, 'used_mib': int(m[3]) >> 20, 'cap_mib': int(m[4]) >> 20}
                    for m in re.finditer(r'tbpool: refused (\d+) bytes at ([\d.]+): used (\d+) cap (\d+)', gpud_text)]
    refusals = len(refusal_rows)
    v = {'side': side, 'scenario': name, 'guest_mib': params['guest_mib'], 'host_pool_cap_mib': params['host_pool_cap_mib'],
         'host_pool_refusals': refusals, 'first_host_pool_refusal': refusal_rows[0] if refusal_rows else None, 'checks': {}}

    def pool(t):
        row = at(host, t)
        return {'used_mib': round(row['used'] / 2**20), 'cap_mib': round(row['cap'] / 2**20), 'failed': row['failed']} if row else None

    def mem(t):
        row = at(samples, t)
        return {'mem_available_mib': mib(row['mem_available_kb']), 'mem_free_mib': mib(row['mem_free_kb']),
                'swap_used_mib': mib(row['swap_total_kb'] - row['swap_free_kb'])} if row else None

    if (out / 'scenario-timeout').exists() and name == 'r7' and (out / 'gpud-killed.txt').exists():
        v.update(failure_shown=True, passed=False,
                 summary='the guest hung after the GPU server died with GPU memory held: ' + (out / 'scenario-timeout').read_text().strip())
        (out / 'verdict.json').write_text(json.dumps(v, indent=1))
        return v
    if (out / 'scenario-timeout').exists() and name == 'oom' and 'wedged' not in (out / 'scenario-timeout').read_text():
        v.update(failure_shown=True, passed=False,
                 summary='the guest made no progress under memory exhaustion (no kill, no exit): ' + (out / 'scenario-timeout').read_text().strip())
        (out / 'verdict.json').write_text(json.dumps(v, indent=1))
        return v
    if (out / 'scenario-timeout').exists() and side == 'new':
        # the old build's GPU wedge is a known defect of that build (vrend's asynchronous program link); on the new one a hang is a failure
        v.update(failure_shown=True, passed=False, summary='HUNG: ' + (out / 'scenario-timeout').read_text().strip())
        (out / 'verdict.json').write_text(json.dumps(v, indent=1))
        return v
    if (out / 'scenario-timeout').exists():
        v.update(wedged=True, failure_shown=False, passed=False,
                 summary='NOT A MEASUREMENT: ' + (out / 'scenario-timeout').read_text().strip())
        (out / 'verdict.json').write_text(json.dumps(v, indent=1))
        return v
    if any(e['event'] == 'gpu-wedged' for e in events):
        v.update(wedged=side == 'old', failure_shown=side == 'new', passed=False,
                 summary=('NOT A MEASUREMENT: ' if side == 'old' else 'HUNG: ') +
                 'every GPU client hung before the load started (virtio-gpu control queue wedged)')
        (out / 'verdict.json').write_text(json.dumps(v, indent=1))
        return v
    if not events or not samples:
        v['summary'] = 'NO EVIDENCE (the guest run did not produce events/samples)'
        v['failure_shown'] = v['passed'] = False
        (out / 'verdict.json').write_text(json.dumps(v, indent=1))
        return v

    if name == 's1':
        vk = jsonl(g / 'vkalloc.jsonl')
        allocs = [r for r in vk if r['event'] == 'alloc']
        failed = [r for r in allocs if not r.get('ok')]
        first = failed[0] if failed else None
        start = next((r for r in vk if r['event'] == 'start'), {})
        # a Vulkan program may hold at most the heap the device advertises: a failure past it is the contract, not the bug
        heap_mib = start.get('heap0_mib')
        within_heap = [r for r in failed if heap_mib is None or r['held_mib'] + r['mib'] <= heap_mib]
        gl = gl_results(g, 'w')
        v['checks'] = {'allocations': len(allocs), 'failed_or_corrupt': len(failed), 'heap0_mib': heap_mib,
                       'failed_within_heap': len(within_heap),
                       'vkalloc_exit': next((e.get('exit') for e in events if e['event'] == 'fill-done'), None),
                       'held_mib': next((r['held_mib'] for r in vk if r['event'] == 'filled'), None),
                       'first_failure': first, 'guest_at_first_failure': mem(first['t']) if first else None,
                       'pool_at_first_failure': pool(first['t']) if first else None,
                       'host_pool_refusal_nearest_first_failure': min(refusal_rows, key=lambda r: abs(r['t'] - first['t'])) if first and refusal_rows else None,
                       'gl_programs_clean': {k: r['clean'] for k, r in gl.items()}}
        v['failure_shown'] = bool(within_heap) and within_heap[0]['mem_available_kb'] >= 1024 * 1024
        v['passed'] = bool(allocs) and not within_heap and all(r['clean'] for r in gl.values())
        refused = v['checks']['host_pool_refusal_nearest_first_failure']
        held = next((r['held_mib'] for r in vk if r['event'] == 'filled'), None)
        v['summary'] = (f"{len(failed)} of {len(allocs)} GPU allocations failed (program exit {v['checks']['vkalloc_exit']}); first at "
                        f"{first['held_mib']} MiB held of a {heap_mib} MiB heap with {mib(first['mem_available_kb'])} MiB available in the guest; "
                        f"host pool refused {refused and refused['bytes_mib']} MiB at {refused and refused['used_mib']}/"
                        f"{refused and refused['cap_mib']} MiB used" if within_heap else
                        f"{held} MiB held: every allocation within the {heap_mib} MiB heap succeeded"
                        f"{'' if all(r['clean'] for r in gl.values()) else '; a desktop GL program was not clean'}" if allocs else
                        f"NO GPU ALLOCATION MADE: {next((r for r in vk if r['event'] == 'fatal'), 'the program reported nothing')}")
    elif name == 's2':
        t0, t1 = event_time(events, 'hog'), event_time(events, 'hog-done')
        window = [s for s in samples if t0 <= s['t'] <= (t1 or 1e18)] if t0 else []
        out_pages = (window[-1]['pswpout'] - window[0]['pswpout']) if window else 0
        swapped_mib = round(out_pages * 4 / 1024, 1)
        host_window = [h for h in host if t0 and t0 <= h['t'] <= (t1 or 1e18)]
        idle_min = round(min((h['cap'] - h['used']) for h in host_window) / 2**20) if host_window else None
        hog = jsonl(g / 'hog.jsonl')
        vk = jsonl(g / 'vkalloc.jsonl')
        v['checks'] = {'swapped_out_mib_during_hog': swapped_mib, 'pool_idle_min_mib_during_hog': idle_min,
                       'guest_at_hog_end': mem(t1) if t1 else None, 'pool_at_hog_end': pool(t1) if t1 else None,
                       'swap_used_max_mib_during_hog': max((mib(w['swap_total_kb'] - w['swap_free_kb']) for w in window), default=None),
                       'hog_sweep_ms': [r['sweep_ms'] for r in hog if r['event'] == 'sweep'],
                       'hog_done': next((r for r in hog if r['event'] == 'done'), None),
                       'gpu_held_mib': next((r['held_mib'] for r in vk if r['event'] == 'filled'), None),
                       'gpu_failures': sum(1 for r in vk if r['event'] == 'alloc' and not r.get('ok'))}
        v['failure_shown'] = swapped_mib >= 64 and idle_min is not None and idle_min >= 1024
        v['passed'] = bool(window) and swapped_mib < 16 and v['checks']['gpu_failures'] == 0
        v['summary'] = f'{swapped_mib} MiB swapped out while running 3072 MiB of programs; the host pool had at least {idle_min} MiB idle the whole time'
    elif name == 's3':
        t_game, t_filled = event_time(events, 'game'), event_time(events, 'game-filled')
        vk = jsonl(g / 'vkalloc.jsonl')
        filled = next((r for r in vk if r['event'] == 'filled'), None)
        game_errors = [r for r in vk if r['event'] == 'alloc' and not r.get('ok')]
        gl = gl_results(g, '')
        control_clean = all(clean_until(r, t_game) for k, r in gl.items() if k.startswith('a')) if t_game else False
        lost = {k: {'exit': r['exit'], 'done': r['done'], 'fatal': r['fatal'], 'first_problem': r['first_problem']}
                for k, r in gl.items() if not r['clean']}
        v['checks'] = {'control_clean_before_game': control_clean, 'game_filled': filled,
                       'game_refusal': game_errors[-1] if game_errors else None,
                       'game_corrupt': sum(1 for r in vk if r['event'] == 'alloc' and r.get('result') == 0 and not r.get('ok')),
                       'pool_when_filled': pool(t_filled) if t_filled else None,
                       'guest_when_filled': mem(t_filled) if t_filled else None,
                       'gl_programs_lost': lost, 'gl_programs_clean': sorted(k for k, r in gl.items() if r['clean']),
                       'window_stale_frames': {k: r['stale_frames'] for k, r in gl.items() if r['stale_frames']}}
        p = v['checks']['pool_when_filled']
        v['failure_shown'] = control_clean and bool(lost) and p is not None and p['used_mib'] >= p['cap_mib'] - 128
        v['passed'] = control_clean and not lost and v['checks']['game_corrupt'] == 0 and bool(game_errors) and \
            all(r.get('result') == -2 for r in game_errors)
        v['summary'] = (f"{len(lost)} of {len(gl)} desktop GL programs lost their graphics after the game filled the pool "
                        f"(pool {p}); {len(gl) - len(lost)} clean")
    elif name == 'acceptance':
        checks = {}
        # A1: from guest memory, no host waits
        a1 = jsonl(g / 'vkalloc-a1.jsonl')
        allocs = [r for r in a1 if r['event'] == 'alloc']
        t_a1, t_filled = event_time(events, 'a1'), next((r['t'] for r in a1 if r['event'] == 'filled'), None)
        before, after = (mem(t_a1), mem(t_filled)) if t_a1 and t_filled else (None, None)
        # the program's own readings, taken right before its first allocation and right after its last
        a1_start, a1_filled = (next((r for r in a1 if r['event'] == e), None) for e in ('start', 'filled'))
        drop = round((a1_start['mem_available_kb'] - a1_filled['mem_available_kb']) / 1024) if a1_start and a1_filled else None
        pool_growth = (pool(t_filled)['used_mib'] - pool(t_a1)['used_mib']) if t_a1 and t_filled and host else None
        held = next((r['held_mib'] for r in a1 if r['event'] == 'filled'), 0)
        slowest = max((r.get('alloc_ms', 0) for r in allocs), default=None)
        checks['A1'] = {'held_mib': held, 'allocations_ok': sum(1 for r in allocs if r.get('ok')), 'allocations': len(allocs),
                        'mem_available_drop_mib': drop, 'host_pool_growth_mib': pool_growth, 'slowest_alloc_ms': slowest,
                        'passed': held == 1024 and all(r.get('ok') for r in allocs) and drop is not None and drop >= 0.9 * 1024
                        and pool_growth is not None and pool_growth <= 64 and slowest is not None and slowest < 500}
        # A2: back on free
        t_done = next((r['t'] for r in a1 if r['event'] == 'done'), None)
        back = mem(t_done + 2) if t_done else None
        checks['A2'] = {'mem_available_before_mib': before and before['mem_available_mib'],
                        'mem_available_2s_after_free_mib': back and back['mem_available_mib'],
                        'passed': bool(before and back and back['mem_available_mib'] >= before['mem_available_mib'] - 64)}
        # A3: GL pixel-correct
        gl = gl_results(g, 'c')
        wsi = {}
        for path in sorted(g.glob('vkwsi-*.jsonl')):
            rows = jsonl(path)
            exit_file = path.with_suffix('.exit')
            wsi[path.stem[6:]] = {'done': next((r for r in rows if r['event'] == 'done'), None),
                                  'mismatches': [r for r in rows if r['event'] in ('mismatch', 'vk_error', 'fatal')][:5],
                                  'exit': int(exit_file.read_text().strip()) if exit_file.exists() else None}
        checks['A3'] = {'programs': {k: {'clean': r['clean'], 'done': r['done'], 'exit': r['exit']} for k, r in gl.items()},
                        'venus_window_readback': wsi,
                        'passed': bool(gl) and all(r['clean'] for r in gl.values()) and bool(wsi) and all(w['exit'] == 0 for w in wsi.values())}
        # A4: a killed process returns everything
        a4 = jsonl(g / 'vkalloc-a4.jsonl')
        a4b = jsonl(g / 'vkalloc-a4b.jsonl')
        t_a4, t_kill = event_time(events, 'a4'), event_time(events, 'a4-kill')
        base, killed = (mem(t_a4), mem(t_kill + 2)) if t_a4 and t_kill else (None, None)
        pool_base, pool_killed = (pool(t_a4), pool(t_kill + 2)) if t_a4 and t_kill and host else (None, None)
        again = next((r for r in a4b if r['event'] == 'done'), None)
        checks['A4'] = {'held_mib_when_killed': next((r['held_mib'] for r in a4 if r['event'] == 'filled'), None),
                        'mem_available_before_mib': base and base['mem_available_mib'],
                        'mem_available_2s_after_kill_mib': killed and killed['mem_available_mib'],
                        'pool_before': pool_base, 'pool_2s_after_kill': pool_killed, 'again': again,
                        'passed': bool(base and killed and killed['mem_available_mib'] >= base['mem_available_mib'] - 64
                                       and pool_base and pool_killed and pool_killed['used_mib'] <= pool_base['used_mib'] + 16
                                       and again and not again['failures'] and not again['corrupt'] and not again['bad_words'])}
        # A5: the guest kernel's blob probe (testbed/guest/tb-gk-blob.c)
        gk_exit = next((e.get('exit') for e in events if e['event'] == 'a5-done'), None)
        checks['A5'] = {'exit': gk_exit, 'checks': jsonl(g / 'gk-blob.jsonl'), 'passed': gk_exit == 0}
        v['checks'] = checks
        v['passed'] = all(c['passed'] for c in checks.values())
        v['failure_shown'] = not v['passed']
        v['summary'] = ', '.join(f"{k} {'pass' if c['passed'] else 'FAIL'}" for k, c in checks.items())
    elif name in ('r3', 'r4', 'r5'):
        def winlat(label):
            rows = jsonl(g / f'winlat-{label}.jsonl')
            return next((r for r in rows if r['event'] == 'done'), None)
        control, loaded, held = winlat('control'), winlat('loaded'), winlat('held')
        vk = jsonl(g / 'vkalloc.jsonl')
        game_errors = [r for r in vk if r['event'] == 'alloc' and not r.get('ok')]
        gl = gl_results(g, 'a')
        checks = {'window_control': control, 'window_held': held, 'window_loaded': loaded,
                  'game_held_mib': next((r['held_mib'] for r in vk if r['event'] == 'filled'), None),
                  'game_refusals': len(game_errors), 'game_corrupt': sum(1 for r in vk if r['event'] == 'alloc' and r.get('result') == 0 and not r.get('ok')),
                  'game_exit': next((e.get('exit') for e in events if e['event'] == 'game-done'), None),
                  'gl_programs_clean': {k: r['clean'] for k, r in gl.items()}}
        if name == 'r4':
            disk = jsonl(g / 'diskread.jsonl')
            checks['disk_reads'] = next((r for r in disk if r['event'] == 'done'), None)
            wire = (out / 'host' / 'wire.log').read_text().splitlines() if (out / 'host' / 'wire.log').exists() else []
            free = [float(line.split()[3]) for line in wire if line[:1].isdigit()]
            checks['host_free_mib_min_max'] = [min(free), max(free)] if free else None
            checks['host_free_band'] = wire[0] if wire else None
        if name == 'r5':
            t0, t1 = event_time(events, 'loaded'), event_time(events, 'loaded-done')
            window = [s for s in samples if t0 and t1 and t0 <= s['t'] <= t1]
            checks['psi_some_avg10_max'] = max((s['psi_some_avg10'] for s in window), default=None)
            checks['psi_full_avg10_max'] = max((s['psi_full_avg10'] for s in window), default=None)
            checks['weston_majflt_during_load'] = next((e.get('weston_majflt') for e in events if e['event'] == 'loaded-done'), None)
            checks['swap_used_max_mib'] = max((mib(s['swap_total_kb'] - s['swap_free_kb']) for s in window), default=None)
            checks['oomd'] = (g / 'oomd.txt').read_text()[:2000] if (g / 'oomd.txt').exists() else None
            checks['game_cgroup'] = next((e for e in events if e['event'] == 'game-cgroup'), None)
        v['checks'] = checks
        ok_window = bool(control and loaded) and not loaded['gl_errors'] and \
            loaded['texture_ms'][1] <= max(5.0, 2 * control['texture_ms'][1]) and loaded['resize_ms'][1] <= max(5.0, 2 * control['resize_ms'][1])
        if name == 'r5':
            # the software GPU of the test bed sets the control's pace; under load the desktop keeps it, its timers keep time and
            # the compositor stays resident (RvFullMemory #7: the compositor paged out)
            ok_window = ok_window and loaded['timer_late_ms'][1] < 50 and (checks['weston_majflt_during_load'] or 0) <= 20
        clean_game = checks['game_corrupt'] == 0 and all(r.get('result') == -2 for r in game_errors)
        v['passed'] = ok_window and clean_game and all(r['clean'] for r in gl.values()) and \
            (name != 'r4' or bool(checks['disk_reads']) and checks['disk_reads']['max_ms'] <= 100)
        v['failure_shown'] = not v['passed']
        v['summary'] = (f"window p99 resize/texture ms: control {control and control['resize_ms'][1]}/{control and control['texture_ms'][1]}, "
                        + (f"game holding its limit {held['resize_ms'][1]}/{held['texture_ms'][1]}, " if held else '') +
                        f"game at its limit and asking {loaded and loaded['resize_ms'][1]}/{loaded and loaded['texture_ms'][1]} "
                        f"(max {loaded and loaded['resize_ms'][2]}/{loaded and loaded['texture_ms'][2]}, timer late p99 {loaded and loaded['timer_late_ms'][1]} ms, "
                        f"GL errors {loaded and loaded['gl_errors']}); game held {checks['game_held_mib']} MiB, exit {checks['game_exit']}"
                        + (f"; disk reads {checks['disk_reads']}" if name == 'r4' else '')
                        + (f"; PSI some/full max {checks['psi_some_avg10_max']}/{checks['psi_full_avg10_max']}, weston major faults "
                           f"{checks['weston_majflt_during_load']}" if name == 'r5' else ''))
    elif name == 'r6':
        def counters(path):
            return {line.split()[0]: int(line.split()[1]) for line in path.read_text().splitlines()} if path.exists() else {}
        before, after = counters(g / 'vmstat-start.txt'), counters(g / 'vmstat-end.txt')
        delta = {k: after.get(k, 0) - before.get(k, 0) for k in after}
        moved, failed_moves = delta.get('pgmigrate_success', 0), delta.get('pgmigrate_fail', 0)
        vk = jsonl(g / 'vkalloc.jsonl')
        allocs = [r for r in vk if r['event'] == 'alloc']
        slow = sorted(r.get('alloc_ms', 0) for r in allocs if r.get('ok'))
        churn = next((r for r in jsonl(g / 'churn.jsonl') if r['event'] == 'done'), None)

        def order9(path):
            if not path.exists():
                return None
            return sum(sum(int(x) for x in line.split()[13:]) for line in path.read_text().splitlines() if 'Normal' in line or 'Movable' in line)
        checks = {'migrations': moved, 'migration_failures': failed_moves,
                  'migration_failure_ratio': round(failed_moves / (moved + failed_moves), 3) if moved + failed_moves else None,
                  'compaction': {k: v_ for k, v_ in delta.items() if k.startswith('compact')},
                  'free_2mib_blocks_at_90pct': order9(g / 'buddyinfo-full.txt'),
                  'pieces_2mib': len(allocs), 'pieces_failed': sum(1 for r in allocs if not r.get('ok')),
                  'piece_alloc_ms_p99_max': [slow[int((len(slow) - 1) * .99)], slow[-1]] if slow else None,
                  'churn': churn}
        v['checks'] = checks
        v['passed'] = bool(slow) and checks['pieces_failed'] == 0 and slow[-1] <= 10 and bool(churn) and not churn['failures'] and \
            not churn['corrupt'] and (checks['migration_failure_ratio'] or 0) < 0.5
        v['failure_shown'] = not v['passed']
        v['summary'] = (f"after 5 min of churn at ~90 %: {checks['pieces_failed']} of {len(allocs)} 2 MiB GPU pieces failed, alloc p99/max "
                        f"{checks['piece_alloc_ms_p99_max']} ms; page moves failed {checks['migration_failure_ratio']}; churn {churn}")
    elif name == 'r7':
        busy = jsonl(g / 'vkalloc-busy.jsonl')
        t_kill = event_time(events, 'busy-kill')
        base = mem(t_kill - 0.5) if t_kill else None
        back = mem(t_kill + 2) if t_kill else None
        # the GPU memory the killed program held, back within 2 s wherever it lived: the guest (new) or the host pool (old)
        held = next((r['held_mib'] for r in busy if r['event'] == 'filled'), None)
        pool_base, pool_back = (pool(t_kill - 0.5), pool(t_kill + 2)) if t_kill and host else (None, None)
        returned = round((back['mem_available_mib'] - base['mem_available_mib']) +
                         ((pool_base['used_mib'] - pool_back['used_mib']) if pool_base and pool_back else 0)) if base and back else None
        after = next((e.get('exit') for e in events if e['event'] == 'after'), None)
        end = next((e for e in events if e['event'] == 'session-end'), None)
        halt_log = (out / 'host' / 'halt.log').read_text() if (out / 'host' / 'halt.log').exists() else ''
        killed_txt = (out / 'gpud-killed.txt').read_text() if (out / 'gpud-killed.txt').exists() else ''
        t_dead = event_time(events, 'gpud-killed')
        checks = {'busy_rounds_before_kill': max((r.get('rounds', 0) for r in busy if r['event'] == 'busy'), default=0),
                  'held_mib_when_killed': held, 'mem_available_before_kill_mib': base and base['mem_available_mib'],
                  'mem_available_2s_after_kill_mib': back and back['mem_available_mib'], 'pool_before_kill': pool_base,
                  'pool_2s_after_kill': pool_back, 'returned_within_2s_mib': returned,
                  'gpud_killed': bool(killed_txt), 'guest_after_gpud_death': {'new_vulkan_program_exit': after, 'holder_alive_at_session_end': end and end.get('held_alive'),
                                                                               'mem_available_20s_after_mib': mem(t_dead + 20)['mem_available_mib'] if t_dead else None},
                  'halt': {k: v_ for k, v_ in re.findall(r'^(HALT|RESET|UNLOAD|ORDERLY_POWEROFF)=(\S+)', halt_log, re.M)}}
        v['checks'] = checks
        v['passed'] = held is not None and returned is not None and returned >= held - 64 and checks['gpud_killed'] and \
            after is not None and after != 124 and checks['halt'].get('HALT') == '0' and checks['halt'].get('RESET') == '0' and \
            checks['halt'].get('UNLOAD') == '0'
        v['failure_shown'] = not v['passed']
        v['summary'] = (f"killed mid-frame holding {held} MiB: {returned} MiB back (guest + host pool) 2 s later; "
                        f"after the GPU server died: a new Vulkan program exited {after} (124 = hung), holder alive {end and end.get('held_alive')}; "
                        f"session end with GPU memory held: {checks['halt']}")
    elif name == 'r8':
        churn = jsonl(g / 'churn.jsonl')
        done = next((r for r in churn if r['event'] == 'done'), None)
        t0, t_settled = event_time(events, 'churn'), event_time(events, 'settled')
        before, settled = (mem(t0), mem(t_settled)) if t0 and t_settled else (None, None)
        pool0, pool1 = (pool(t0), pool(t_settled)) if t0 and t_settled and host else (None, None)
        progress = [r for r in churn if r['event'] == 'progress' and r['live_mib'] > 0]
        # What the churn's live buffers cost on top of their size, in the guest (new) or the host pool (old), from the
        # moment all 16 devices exist (the devices' own memory is not the buffers')
        ready = next((r for r in churn if r['event'] == 'ready'), None)
        pool_ready = pool(ready['t']) if ready and host else None
        overhead = []
        for r in progress[len(progress) // 2:]:
            guest_cost = (ready['mem_available_kb'] - r['mem_available_kb']) / 1024 if ready else None
            host_row = at(host, r['t'])
            host_cost = (host_row['used'] / 2**20 - pool_ready['used_mib']) if host_row and pool_ready else None
            cost = max(c for c in (guest_cost, host_cost) if c is not None) if (guest_cost is not None or host_cost is not None) else None
            if cost is not None:
                overhead.append(round((cost - r['live_mib']) / r['live_mib'], 3))
        checks = {'churn': done, 'mem_available_before_mib': before and before['mem_available_mib'],
                  'mem_available_after_mib': settled and settled['mem_available_mib'], 'pool_before': pool0, 'pool_after': pool1,
                  'unowned_fraction_median': sorted(overhead)[len(overhead) // 2] if overhead else None}
        v['checks'] = checks
        v['passed'] = bool(done) and not done['failures'] and not done['corrupt'] and bool(before and settled) and \
            settled['mem_available_mib'] >= before['mem_available_mib'] - 64 and bool(pool0 and pool1) and \
            pool1['used_mib'] <= pool0['used_mib'] + 16 and checks['unowned_fraction_median'] is not None and checks['unowned_fraction_median'] < 0.05
        v['failure_shown'] = not v['passed']
        v['summary'] = (f"10 min of 16 devices churning small buffers: memory not owned by a live buffer {checks['unowned_fraction_median']} of the live amount; "
                        f"after: MemAvailable {checks['mem_available_before_mib']} -> {checks['mem_available_after_mib']} MiB, pool {pool0} -> {pool1}")
    elif name == 'oom':
        kills = (g / 'oom-kills.txt').read_text() if (g / 'oom-kills.txt').exists() else ''
        victims = re.findall(r'Killed process \d+ \(([^)]+)\)', kills)
        survivors = next((e for e in events if e['event'] == 'survivors'), {})
        checks = {'victims': victims, 'survivors': survivors, 'kills': kills[-2000:]}
        v['checks'] = checks
        v['passed'] = bool(victims) and victims[0] == 'tb-vkalloc' and survivors.get('steam') == 1
        v['failure_shown'] = not v['passed']
        v['summary'] = f"out of memory: killed {victims or 'nothing'}; still alive: GPU holder {survivors.get('game')}, the 25 % program {survivors.get('steam')}"
    elif name == 'killwait':
        rows = jsonl(g / 'gk-kill.jsonl')
        check = next((r for r in rows if r.get('check') == 'killed-wait'), None)
        v['checks'] = {'killed_wait': check}
        v['passed'] = bool(check and check.get('pass'))
        v['failure_shown'] = not v['passed']
        v['summary'] = (f"killed in a GPU command: reaped after {check.get('reaped_s')} s; MemFree {check.get('mem_free_kb_before')} -> "
                        f"{check.get('while_stopped')} (server stopped) -> {check.get('after')} kB" if check else 'no result')
    elif name == 'modeswitch':
        rows = jsonl(g / 'modeswitch.jsonl')
        modes = [r for r in rows if r['event'] == 'mode']
        done = next((r for r in rows if r['event'] == 'done'), None)
        bad = [r for r in rows if r['event'] in ('failure', 'fatal')]
        ring = out / 'host' / 'core-ring.log'
        ring = ring.read_text(errors='replace') if ring.exists() else gzip.decompress((out / 'host' / 'core-ring.log.gz').read_bytes()).decode(errors='replace')
        owner = [tuple(map(int, m)) for m in re.findall(r'gpu retire kind=owner n=(\d+) total=(\d+)/(\d+)', ring)]
        waiting = {}
        for res, ms in re.findall(r'gpu retire proof still waiting kind=3 res=(\d+) waited_ms=(\d+)', ring):
            waiting[int(res)] = max(waiting.get(int(res), 0), int(ms))
        held = 'never retired' in gpud_text
        level = [r['available_mib'] for r in modes[2::2]]          # the same mode each time, after both were shown once
        v['checks'] = {'modes': len(modes), 'black': [f"{r['n']}: {r['size']}" for r in modes if not r['lit_percent']],
                       'slowest_mode_s': max((r['seconds'] for r in modes), default=None), 'failures': len(bad), 'first_failures': bad[:8],
                       'core_gpu_errors': [line[-60:] for line in re.findall(r'.*gpu io_error #.*', ring)][:8],
                       'freed_buffers': sum(n for n, _, _ in owner), 'freed_buffer_wait_ms_max': max((m for _, _, m in owner), default=None),
                       'held_texture': held, 'idle_contexts': sum(r.get('idle_contexts', 0) for r in rows if r['event'] == 'client-done'), 'pages_waited_over_5_s': waiting, 'available_mib': level, 'done': done}
        v['passed'] = (bool(done) and not done['black'] and not done['failures'] and len(waiting) == held and not v['checks']['core_gpu_errors'] and
                       len(level) > 2 and v['checks']['idle_contexts'] == 16 and level[0] - level[-1] < 64)
        v['failure_shown'] = bool(modes) and not v['passed']
        v['summary'] = (f"{len(v['checks']['black'])} of {len(modes)} modes ended with a black screen; {len(bad)} buffers, textures or framebuffers failed; "
                        f"{len(waiting)} freed textures waited over 5 s for their pages ({int(held)} held on purpose); free memory {level[:1]} -> {level[-1:]} MiB" if modes else
                        f'no mode shown: {bad[:1]}')
    elif name == 'vkwindow':
        gl = gl_results(g, '')
        wsi = {path.stem[6:]: {'done': next((r for r in jsonl(path) if r['event'] == 'done'), None),
                               'exit': int(path.with_suffix('.exit').read_text()) if path.with_suffix('.exit').exists() else None}
               for path in sorted(g.glob('vkwsi-*.jsonl'))}
        ring = out / 'host' / 'core-ring.log'
        ring = ring.read_text(errors='replace') if ring.exists() else gzip.decompress((out / 'host' / 'core-ring.log.gz').read_bytes()).decode(errors='replace')
        waiting = {}
        for kind, res, ms in re.findall(r'gpu retire proof still waiting kind=(\d+) res=(\d+) waited_ms=(\d+)', ring):
            waiting[f'{kind}/{res}'] = max(waiting.get(f'{kind}/{res}', 0), int(ms))
        held = {k: ms for k, ms in waiting.items() if ms >= 30000}       # on a loaded software GPU a proof can take seconds
        v['checks'] = {'programs': {k: {'clean': r['clean'], 'exit': r['exit']} for k, r in gl.items()}, 'vulkan_windows': wsi,
                       'waited_over_5_s': len(waiting), 'waited_over_30_s': held}
        v['passed'] = len(gl) == 20 and all(r['clean'] for r in gl.values()) and len(wsi) == 4 and all(w['exit'] == 0 for w in wsi.values()) and not held
        v['failure_shown'] = not v['passed']
        v['summary'] = (f"{sum(r['clean'] for r in gl.values())} of 20 GL programs and {sum(w['exit'] == 0 for w in wsi.values())} of 4 Vulkan windows clean; "
                        f"{len(waiting)} frees waited over 5 s, {len(held)} over 30 s")
    elif name == 'threads':
        rounds = [r for path in sorted(g.glob('threads-*.jsonl')) for r in jsonl(path)]
        stacks = {e['event']: e['stacks'] for e in events if 'stacks' in e}
        checks = {'threads_created': sum(r['created'] for r in rounds if r['round'] == 2), 'stacks': stacks,
                  'create_ms_max': max((r['create_ms'] for r in rounds), default=None)}
        v['checks'] = checks
        # the kernel keeps 32 stacks of ended threads for the next ones
        v['passed'] = (len(rounds) == 10 and all(r['created'] == 500 for r in rounds) and stacks.get('threads-peak', 0) - stacks.get('threads', 0) >= 2400
                       and stacks.get('threads-ended', 1 << 30) - stacks['threads'] <= 40)
        v['failure_shown'] = not v['passed']
        v['summary'] = (f"{checks['threads_created']} threads at once, twice: {stacks.get('threads')} stacks before, {stacks.get('threads-peak')} at the peak, "
                        f"{stacks.get('threads-ended')} after they ended")
    elif name == 'load':
        ours, limits = ({r['part']: r for r in jsonl(path) if 'part' in r} for path in (g / 'load.jsonl', out / 'limits.jsonl'))
        checks = {'load': ours.get('load')}
        for part in ('disk', 'shaders', 'uploads', 'cpu'):
            alone = ours.get(part)
            limit = alone and alone['blocks'] * BLOCK_US / 1e6 if part == 'disk' else (limits.get(part) or {}).get('seconds')
            checks[part] = {'seconds': alone and alone['seconds'], 'limit': limit and round(limit, 3),
                            'passed': bool(alone and limit) and not alone['wrong'] and alone['seconds'] * 0.8 <= limit}
        whole = ours.get('load')
        checks['disk']['blocks'] = ours.get('disk') and ours['disk']['blocks']
        v['checks'] = checks
        v['passed'] = bool(whole) and not whole['wrong'] and all(checks[part]['passed'] for part in ('disk', 'shaders', 'uploads', 'cpu'))
        v['failure_shown'] = not v['passed']
        v['summary'] = 'alone/limit s: ' + ', '.join(f"{part} {checks[part]['seconds']}/{checks[part]['limit']}" for part in ('disk', 'shaders', 'uploads', 'cpu'))
        if whole:
            busy = sum(whole[f'{part}_s'] for part in ('disk', 'shaders', 'uploads', 'cpu'))
            v['summary'] += f"; all at once {whole['seconds']} s: " + ', '.join(
                f"{part} {100 * whole[f'{part}_s'] / busy:.0f} %" for part in ('disk', 'shaders', 'uploads', 'cpu'))
    elif name == 'readback':
        gl = gl_results(g, 'a')
        winlat_done = next((r for r in jsonl(g / 'winlat-control.jsonl') if r['event'] == 'done'), None)
        checks = {'programs': {k: {'clean': r['clean'], 'stale_frames': r['stale_frames'], 'done': r['done'], 'exit': r['exit']} for k, r in gl.items()},
                  'resizing_window': winlat_done}
        v['checks'] = checks
        v['passed'] = bool(gl) and all(r['clean'] and not r['stale_frames'] for r in gl.values()) and bool(winlat_done)
        v['failure_shown'] = not v['passed']
        v['summary'] = ('every window read-back was the frame just drawn' if v['passed'] else
                        'window read-backs wrong: ' + ', '.join(f"{k}: stale {r['stale_frames']}, bad pixels {(r['done'] or {}).get('bad_pixels')}, exit {r['exit']}"
                                                                for k, r in gl.items()))
    elif name == 'zink':
        rows = jsonl(g / 'glstream.jsonl')
        t_created = next((r['t'] for r in rows if r['event'] == 'created'), None)
        t_stream = next((r['t'] for r in rows if r['event'] == 'streaming'), None)
        done = next((r for r in rows if r['event'] == 'done'), None)
        t0 = event_time(events, 'zink')
        stream_host = [h for h in host if t_stream and done and t_stream <= h['t'] <= done['t']]
        checks = {'resources_mib': next((r['buffers_mib'] + r['textures_mib'] for r in rows if r['event'] == 'created'), None),
                  'guest_before_mib': mem(t0) if t0 else None, 'guest_created_mib': mem(t_created) if t_created else None,
                  'guest_streaming_end_mib': mem(done['t']) if done else None,
                  'host_pool_before_mib': pool(t0)['used_mib'] if t0 and host else None,
                  'host_pool_created_mib': pool(t_created)['used_mib'] if t_created and host else None,
                  'host_pool_streaming_max_mib': round(max(h['used'] for h in stream_host) / 2**20) if stream_host else None,
                  'host_pointer_imports_created_mib': round(at(host, t_created).get('host_pointer_import_bytes', 0) / 2**20) if t_created and host else None,
                  'done': done}
        # On the console the memory Zink takes instead of a resource's guest storage comes from the arena; here it is a
        # host allocation through the pool layer, while the storage stays charged in the guest.
        moved = (checks['host_pool_streaming_max_mib'] - checks['host_pool_created_mib']) if stream_host and checks['host_pool_created_mib'] is not None else None
        checks['host_memory_taken_while_streaming_mib'] = moved
        v['checks'] = checks
        v['passed'] = bool(done) and not done['bad_reads'] and not done['gl_errors']
        v['failure_shown'] = None
        v['summary'] = (f"{checks['resources_mib']} MiB of GL resources: host memory taken beside their guest storage while streaming {moved} MiB "
                        f"(pool {checks['host_pool_before_mib']} -> {checks['host_pool_created_mib']} -> max {checks['host_pool_streaming_max_mib']} MiB); "
                        f"guest MemAvailable {checks['guest_before_mib'] and checks['guest_before_mib']['mem_available_mib']} -> "
                        f"{checks['guest_created_mib'] and checks['guest_created_mib']['mem_available_mib']} MiB")
    stale = {k: [r['stale_frames'], (r['done'] or {}).get('stale_depth_max')] for k, r in gl_results(g, '').items() if r['stale_frames']}
    if stale:
        # a window read-back that returned a whole earlier frame: a display-ordering defect, reported beside the verdict
        v['window_stale_frames'] = stale
        v['summary'] += f"; window read-backs of an earlier frame (count, frames back): {stale}"
    (out / 'verdict.json').write_text(json.dumps(v, indent=1))
    return v


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('side', choices=('old', 'new', 'evaluate', 'down', 'vm', 'guest'))
    p.add_argument('path', nargs='?', help='evaluate: the scenario evidence directory; vm/guest: the command')
    p.add_argument('--scenario', action='append', choices=(*SCENARIOS, 'calls'), help='default: all; calls: testbed/calls.py, on its own')
    p.add_argument('--skip-build', action='store_true', help='reuse the blob and the VM build already staged for this side')
    p.add_argument('--profile', choices=('profiled', 'release'), default='profiled', help='the build profile of the core and its kernel (docs/BUILD_PROFILES.md)')
    p.add_argument('--ktrace-gpud', action='store_true', help="trace gpud's system calls; the run gets host/gpud-munmap.txt (unmaps and replies)")
    a = p.parse_args()
    if a.scenario == ['calls']:
        import calls
        return calls.main()
    global KTRACE_GPUD, PROFILE
    KTRACE_GPUD = '1' if a.ktrace_gpud else ''
    PROFILE = a.profile
    if a.side == 'evaluate':
        print(json.dumps(evaluate(a.path), indent=1))
        return 0
    if a.side in ('vm', 'guest'):
        r = (vm if a.side == 'vm' else guest)(a.path, timeout=3600, check=False, input=sys.stdin.read() if not sys.stdin.isatty() else None)
        print(r.stdout, end='')
        print(r.stderr, end='', file=sys.stderr)
        return r.returncode
    if a.side == 'down':
        harness('reset', timeout=300)
        return 0
    side_dir = TESTBED / 'artifacts' / a.side
    side_dir.mkdir(parents=True, exist_ok=True)
    if not a.skip_build:
        prepare_sources(a.side, side_dir)
        build_blob(a.side, side_dir)
    vm_up()
    vm_stage(a.side, side_dir, build=not a.skip_build)
    golden(a.side)
    results = {}
    failed = False
    for name in a.scenario or SCENARIOS:
        for attempt in range(3):
            results[name] = scenario(a.side, name, side_dir)
            if not results[name].get('wedged'):
                break
            log(f'{a.side} {name}: GPU control queue wedged before the measurement (attempt {attempt + 1}); booting again')
    summary_path = side_dir / 'summary.json'
    summary = json.loads(summary_path.read_text()) if summary_path.exists() else {}
    summary.update({k: {'summary': v['summary'], 'failure_shown': v['failure_shown'], 'passed': v['passed']} for k, v in results.items()})
    summary_path.write_text(json.dumps(summary, indent=1))
    for k, v in results.items():
        expected = v['failure_shown'] if a.side == 'old' else v['passed']
        print(f"{a.side} {k}: {'AS EXPECTED' if expected else 'NOT AS EXPECTED'}: {v['summary']}")
        failed |= not expected
    return int(failed)


if __name__ == '__main__':
    sys.exit(main())
