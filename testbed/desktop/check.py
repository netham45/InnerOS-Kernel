#!/usr/bin/env python3
"""The release check: one short run of the user's Bazzite desktop on the whole stack, on kvmhost. One command, one result, about 10 minutes.

    testbed/desktop/check.py --frontend REV --core REV --usbipd REV --launcher REV
    testbed/desktop/check.py --profile release ...                   # the same on the build without profiling (docs/BUILD_PROFILES.md)
    testbed/desktop/check.py --only windows ...                      # only the parts a change touches; that gives no release result
    testbed/desktop/check.py image                                   # once: installs Bazzite on kvmhost, about 35 minutes
    testbed/desktop/check.py proton                                  # once, and for a newer one: Proton as Steam has it now
    testbed/desktop/check.py judge testbed/artifacts/desktop/RUN      # judges saved evidence again

REV is a commit or tag (default: HEAD) of ~/ps5_wayland, ~/lkl-freebsd, ~/inneros/inneros-usbipd and ~/inneros/InnerOS-Launcher. The check itself is
taken from one commit as well (--testbed, default: HEAD): nobody's half-done edit gets into a run. --testbed working takes the files as they are now, to
try a change of the check: no release result.
It waits until kvmhost has the memory, then takes the locks it needs in /root/lanes together (take), builds in one of three places (build-place.sh) and in
a VM, and runs vm/run.py in another. What runs, all of it the real thing unless said:
Bazzite with KWin, Plasma and Steam, installed by the InnerOS installer -> the guest's Mesa -> our guest kernel (SMP) -> our core ->
gpud with our virglrenderer patches -> Zink with our Mesa patches -> a Vulkan layer with RADV's own code for freed buffers -> lavapipe.
gpud runs inside our compositor, built as for the PS5, and the pictures are what that compositor puts out, the pointer included.

Stand-ins: bed/sony.c for Sony's libraries (video output, direct memory), bed/session.c for the core's loader and BOOT, layer/ for RADV's
memory rules (freed buffers, image sizes), FreeBSD's PulseAudio for ours, vm/game_load.c and proton/ for the games. So this can't see: RADV itself (its
compiler, formats, tiling, lost GPU, long waits), Sony's kernel, scheduler and disk, our PS5 loader, sleep, Proton 11.0 (only Steam accounts get it), and
real speed: the CPU draws the picture. NOT_COVERED says so in every result.

The first run of a version builds it (on kvmhost and in the VM); later runs reuse it. Evidence: testbed/artifacts/desktop/RUN/.
Exit status 0: PASS, 1: FAIL, 2: no result (a part was left out, or the check itself didn't work)."""
import argparse
import atexit
import contextlib
import hashlib
import importlib.util
import json
import os
import re
import shlex
import shutil
import subprocess
import sys
import threading
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent
TREE = HERE.parent.parent                   # what this check consists of: the working tree, or a copy of one commit (from_commit)
ROOT = Path(os.environ.get('TB_REPO') or TREE)      # the repository
FRONTEND = Path(os.environ.get('TB_FRONTEND') or Path.home() / 'ps5_wayland')
USBIPD, LAUNCHER = Path.home() / 'inneros/inneros-usbipd', Path.home() / 'inneros/InnerOS-Launcher'
sys.path[:0] = [str(TREE / 'scripts/kvm-kmod')]
from vm_key import resolve_ssh_key  # noqa: E402

HOST = 'kvmhost'
STORE = '/root/dgate'                       # on kvmhost: the installed Bazzite disk, the FreeBSD base, built pieces
TB = '/home/builder/tb'                     # in the VM
SLOT = int(os.environ.get('TB_SLOT') or 2)  # kvm-kmod.py's VM slot
PROFILE = 'profiled'                        # --profile: the build profile of the core, its kernel and the frontend
BUILD_SLOT, BUILD_VM_MIB, BUILD_ROOM_MIB, BUILD_CPUS = 4, 4096, 8192, 4
GUEST_CPUS, VM_CPUS = 6, 8                  # two more for what the console's GPU does: without them the guest's own stand still for up to 0.1 s, and 10 are more than kvmhost has free
GUEST_MIB, HOST_MIB = int(os.environ.get('TB_GUEST_MIB') or 10240), 736     # the guest's memory as on the console, GPU memory included; the host's own GPU memory
VM_MIB = GUEST_MIB + 2560
FILES_MIB, ROOM_MIB = 2304, VM_MIB + 7168   # the game's files in memory (fast_disks); with them, the swap disk and the VM itself
OTHER_LIMIT = 'systemd-run --scope -q --slice=build.slice -p MemoryMax=2G -p CPUQuota=400%'
# build-place.sh gives every build the same: what an earlier core compiled is not compiled again
CCACHE = 'CORE_COMPILER_CACHE=ccache CCACHE_BASEDIR=/root CCACHE_NOHASHDIR=true'
SSH_OPTS = ['-o', 'BatchMode=yes', '-o', 'IdentitiesOnly=yes', '-o', 'StrictHostKeyChecking=no', '-o', 'UserKnownHostsFile=/dev/null',
            '-o', 'LogLevel=ERROR', '-o', 'ConnectTimeout=20', '-o', 'ServerAliveInterval=15', '-o', 'ServerAliveCountMax=8']
VM_KEY = str(resolve_ssh_key(ROOT))


def use_slot(slot):
    """The VM that everything below talks to."""
    global SLOT, VM_SSH, HOST_TO_VM
    SLOT, port = slot, str(2300 + slot * 10)
    VM_SSH = ['ssh', '-i', VM_KEY, *SSH_OPTS, '-o', f'ProxyCommand=ssh -o BatchMode=yes {HOST} -W %h:%p', '-p', port]
    HOST_TO_VM = shlex.join(['ssh', '-i', '/root/klkl/id_ed25519', *SSH_OPTS, '-p', port])


use_slot(SLOT)
# A core revision whose core/include/lkl_target.h has the shared console block takes the console's options by itself. Older revisions are given
# them here: the console's trace options (the GPU lines the verdict reads exist only with them) and its GPU device (the compositor shows the
# guest's own screen buffers and its pointer, textures use guest pages in place, submits are joined and answered later, the cursor has its own
# lane, EDID).
SHARED_BLOCK = 'tests/console_options_host.py'          # the header names its check beside the block
OLD_OPTIONS = ('-DLKL_TARGET_GPU_CTX_TRACE=1 -DLKL_GPU_RES_TRACE=1 -DLKL_GPU_BLOB_TRACE=1 '
               '-DLKL_GPU_ZC_PRESENT=1 -DLKL_TARGET_GUEST_POINTER=1 -DLKL_GPU_STAGING=0 -DLKL_GPU_ASYNC_STATUS=1 -DLKL_GPU_COALESCE=8 '
               '-DLKL_GPU_SETTLE_TARGETED=1 -DLKL_GPU_CURSOR_LANE=1 -DLKL_GPU_EDID=1')


# What must hold, by the ids that release-check.json uses (the publishing script reads them). The first ones are found by vm/run.py, those after "from the
# logs" by judge().
RULES = {
    'launch_again': 'a launch over a killed, frozen session',
    'clock': 'the clock is right at the start',
    'wallpaper': 'the desktop has its wallpaper, one picture of 34 MB',
    'pins': "a pinned game's start reaches Steam while Steam is starting, and a pinned program starts",
    'steam': 'Steam opens and downloads',
    'game_gpu': 'a game gets the real GPU, on the desktop and in Steam\'s container',
    'vulkan_windows': 'a Vulkan window shows its picture',
    'killed_program': 'a program killed with waiting GPU work leaves nothing behind',
    'shader_rebuild': "a game's shaders are built anew by twelve programs at once",
    'proton_d3d12': 'a Direct3D 12 game starts under Proton and draws every frame right',
    'proton_no_copies': "a Direct3D 12 game hears that the GPU shares the CPU's memory, gets its depth buffer and copies none of its buffers",
    'proton_d3d11': 'a Direct3D 11 game does',
    'proton_display': "both games' frames go to the display without a copy",
    'proton_files': 'a Windows game reads its files right',
    'proton_protection': "a Windows game's copy protection gets its own system calls and debug registers",
    'proton_controller': 'a Windows game gets every press of a controller, and turns its motors',
    'game_window': "the game's picture is on the television",
    'no_copy': 'the fullscreen game goes to the display without a copy',
    'game_level': 'a game loads a level as fast as before',
    'game_changes': 'level changes leave no late frames',
    'desktop': 'never black, and the pointer is where it clicks',
    'refresh_120': '120 Hz',
    'controller': 'a controller plugged in during the game works, its motors too',
    'sound': 'sound plays without a gap during the game',
    'container': 'a container runs during the game',
    'usb': 'a USB stick copies during the game',
    'memory_back': "the game's memory is back a second after it quits",
    'game_memory': 'a bigger program gets everything, the desktop stays smooth',
    'programs_back': 'the desktop\'s programs are usable at once afterwards',
    'close': 'closing while the disk is busy loses nothing',
    'power_off': "powering off from Linux's menu ends the session",
    # from the logs
    'buffers_refused': 'no GPU buffer refused',
    'submissions_refused': 'no GPU command submission refused',
    'pictures_refused': 'no display update refused',
    'gl_commands': 'gpud runs every GL command',
    'framebuffers': 'no broken framebuffer',
    'queue_moves': 'the GPU command queue keeps moving',
    'memory_freed': 'freed memory comes back',
    'picture': 'the picture follows every step',
    'cursor': 'the cursor is on the picture',
    'stale_frame': 'no picture is older than one that was shown before it',
    'crashes': 'no program crashed or was killed',
    'kernel_quiet': 'the kernel stays quiet',
}
PARTS = ('relaunch', 'pins', 'steam', 'windows', 'killed', 'frames', 'proton', 'game', 'desktop', 'devices', 'close', 'poweroff')
TIMED = {'steam', 'killed', 'proton', 'game'}       # these have kvmhost to themselves
NOT_COVERED = "a real PS5 GPU and its driver, Sony's scheduler and disk, the PS5 loader and the launcher, Proton 11.0"



class Broken(Exception):
    """The check itself failed: no verdict about the build."""


class NoRoom(Broken):
    """Somebody else took the memory meanwhile."""


def log(*parts):
    print(time.strftime('%H:%M:%S'), *parts, flush=True)


def run(argv, timeout=600, check=True, **kw):
    r = subprocess.run(argv, capture_output=True, text=True, timeout=timeout, **kw)
    if check and r.returncode:
        raise Broken(f'{shlex.join(argv)[:300]}: {r.returncode}\n{r.stdout[-3000:]}{r.stderr[-3000:]}')
    return r


def kvm(command, **kw):
    return run(['ssh', '-o', 'BatchMode=yes', HOST, command], **kw)


def vm(command, **kw):
    return run([*VM_SSH, 'root@127.0.0.1', '/bin/sh -c ' + shlex.quote(command)], **kw)


def harness(*argv, timeout=900):
    until = time.monotonic() + 300
    while True:
        r = run([sys.executable, str(TREE / 'scripts/kvm-kmod.py'), argv[0], '--slot', str(SLOT), *argv[1:]], timeout=timeout, check=False)
        if '"lock_wait_timed_out": true' not in r.stdout or time.monotonic() > until:
            break
        time.sleep(5)                       # another command is at work on this VM
    if r.returncode:
        try:
            error = json.loads(r.stdout.strip().splitlines()[-1])['error']
        except (ValueError, KeyError, IndexError):
            error = (r.stdout + r.stderr)[-2000:]
        raise Broken(f'kvm-kmod {argv[0]}: {error}')


def git(repo, *argv):
    return run(['git', '-C', str(repo), *argv]).stdout.strip()


# ---- the pieces, each built once per version -------------------------------------------------------------------------
def stage_sources(repo, rev, where, paths=()):
    archive = subprocess.Popen(['git', '-C', str(repo), 'archive', rev, *paths], stdout=subprocess.PIPE)
    subprocess.run(['ssh', '-o', 'BatchMode=yes', HOST, f'rm -rf {where} && mkdir -p {where} && tar -xf - -C {where}'], stdin=archive.stdout,
                   check=True, timeout=600)
    if archive.wait():
        raise Broken(f'git archive {rev} of {repo}')


def core_blob(rev, name, options):
    """The core test blob with the guest kernel, SMP as on the console."""
    src = f'{STORE}/src/{name}'
    stage_sources(ROOT, rev, src)
    kvm(f"cd {src} && {CORE_EDIT} && printf '\\nCORE_CFLAGS += {options}\\n' >> core/build/core.mk && git init -q && git add -A && "
        f"git -c user.name=testbed -c user.email=testbed@localhost commit -q -m '{rev}'")
    r = kvm(f'cd {src} && {CCACHE} {OTHER_LIMIT} nice make core-blob PRIVATE=dgate LKL_CORE_TEST=1 CORE_SMP=1 CORE_USBIP=1 CORE_JOBS={BUILD_CPUS} INNEROS_PROFILE={PROFILE} '
            f'CORE_LKL_SOURCE=/root/testbed/src/lkl.git > {STORE}/{name}.log 2>&1; echo EXIT=$?; tail -20 {STORE}/{name}.log', timeout=3000)
    if 'EXIT=0' not in r.stdout:
        raise Broken(f'the core did not build:\n{r.stdout[-3000:]}')


def have(name):
    return kvm(f'test -f {STORE}/pieces/{name}.tar', check=False).returncode == 0


def piece(kind, name, *argv):
    """Builds one piece in the VM and keeps it on kvmhost."""
    r = vm(f'sh {TB}/testbed/desktop/vm/pieces.sh {kind} {name} {" ".join(argv)} > {TB}/{name}.log 2>&1; echo EXIT=$?; tail -30 {TB}/{name}.log; grep -m 5 -A 4 "error: " {TB}/{name}.log', timeout=7200, check=False)
    if 'EXIT=0' not in r.stdout:
        raise Broken(f'{kind} did not build:\n{r.stdout[-4000:]}')
    kvm(f'mkdir -p {STORE}/pieces && {HOST_TO_VM} root@127.0.0.1 tar -C {TB} -cf - {name} > {STORE}/pieces/{name}.tar.new && '
        f'mv {STORE}/pieces/{name}.tar.new {STORE}/pieces/{name}.tar', timeout=1200)


def prepare(core_rev, frontend_rev, usbipd_rev):
    """Builds what isn't there yet, in a VM of its own beside whatever runs."""
    options = '' if SHARED_BLOCK in git(ROOT, 'show', f'{core_rev}:core/include/lkl_target.h') else OLD_OPTIONS
    if kvm(f'test -f {STORE}/image/deployment.json', check=False).returncode:
        raise Broken('there is no Bazzite disk on kvmhost yet: run `testbed/desktop/check.py image` once')
    # named after what goes into them, so a commit that changes only tests, docs or this check builds nothing
    entries = lambda repo, rev, *paths: [line for line in git(repo, 'ls-tree', rev, *paths).splitlines() if line.split('\t')[1].split('/')[-1] not in NOT_BUILT]
    profile = () if PROFILE == 'profiled' else (PROFILE,)
    core = f'core-{digest(*entries(ROOT, core_rev), options, CORE_EDIT, 'usbip', *profile)}'
    mesa = 'mesa-' + digest(*(git(FRONTEND, 'rev-parse', f'{frontend_rev}:{p}') for p in ('deps/mesa/patches', 'deps/versions.lock.json')),
                            (HERE.parent / 'vm/mesa.sh').read_text(), (HERE / 'vm/pieces.sh').read_text(), (HERE / 'vm/mesa_heap.c').read_text(), (HERE / 'layer/radv_retire.py').read_text(),
                            *(p.read_text() for p in sorted((HERE.parent / 'vm/mesa-patches').glob('*.patch'))))
    # the frontend is linked to that Mesa by its path, and compiled with the core's headers
    frontend = 'frontend-' + digest(*entries(FRONTEND, frontend_rev, 'deps', 'common/', 'env', 'gpu-server/', 'compositor/'),
                                    git(ROOT, 'rev-parse', f'{core_rev}:core/include'), bed_id(), mesa, *profile)
    usbipd = f'usbipd-{usbipd_rev[:12]}'
    pieces = (core, mesa, frontend, usbipd)
    if all(map(have, pieces)):
        return pieces
    held, slot = [], SLOT
    try:
        if not have(core):
            held.append(hold(f'the build of {core}', f'mkdir -p {STORE}/src && flock {STORE}/src/{core}.lock'))
            if not have(core):                              # someone else may have built it meanwhile
                place = hold('a build place', f'bash -c {shlex.quote((HERE / "build-place.sh").read_text())} build-place')
                try:
                    log(f'building the core {core_rev[:12]}')
                    core_blob(core_rev, core, options)
                finally:
                    place.terminate()
        # the rest is made in the build VM, by one check at a time
        use_slot(BUILD_SLOT)
        missing = []

        def start():
            missing[:] = [n for n in pieces if not have(n)]
            if missing:
                vm_up(BUILD_VM_MIB, BUILD_CPUS, disks=False)
        held.append(take(('build-vm',), BUILD_VM_MIB, BUILD_ROOM_MIB, 0, start))
        if missing:
            try:
                build_pieces(usbipd_rev, frontend_rev, pieces, missing)
            finally:
                harness('reset', timeout=300)
    finally:
        use_slot(slot)
        for lock in held:
            lock.terminate()
    return pieces


def build_pieces(usbipd_rev, frontend_rev, pieces, missing):
    core, mesa, frontend, usbipd = pieces
    kvm(f'renice -n 10 -g $(ps -o pgid= -p $(cat /root/klkl/slot{SLOT}/qemu.pid)) >/dev/null; renice -n 10 -p $(cat /root/klkl/slot{SLOT}/qemu.pid) >/dev/null', check=False)
    load([n for n in pieces if n not in missing])
    build(core, mesa, frontend, frontend_rev, missing)
    if usbipd in missing:
        stage_sources(USBIPD, usbipd_rev, f'{STORE}/src/{usbipd}')
        kvm(f'tar -C {STORE}/src -cf - {usbipd} | {HOST_TO_VM} root@127.0.0.1 "tar -C {TB} -xf - && cd {TB}/{usbipd} && gmake freebsd && cp build/freebsd/usbipd tests/usbip.py ." && '
            f'{HOST_TO_VM} root@127.0.0.1 tar -C {TB} -cf - {usbipd} > {STORE}/pieces/{usbipd}.new && mv {STORE}/pieces/{usbipd}.new {STORE}/pieces/{usbipd}.tar '
            f'&& rm -rf {STORE}/src/{usbipd}')


def load(pieces):
    vm(f'mkdir -p {TB}/src {TB}/runs {TB}/testbed')
    run(['rsync', '-a', '--delete', '--exclude=__pycache__', '--exclude=artifacts', '--exclude=archives', '-e', shlex.join(VM_SSH), f'{HERE.parent}/',
         f'root@127.0.0.1:{TB}/testbed/'], timeout=300)
    for name in pieces:
        kvm(f'{HOST_TO_VM} root@127.0.0.1 tar -C {TB} -xf - < {STORE}/pieces/{name}.tar', timeout=1200)


def build(core, mesa, frontend, frontend_rev, missing):
    if core in missing:
        kvm(f"rsync -a --delete --exclude=/.git/ --exclude=/build/dgate/src/ -e {shlex.quote(HOST_TO_VM)} {STORE}/src/{core}/ "
            f'root@127.0.0.1:{TB}/src/{core}/ && rm -rf {STORE}/src/{core}', timeout=1200)
        piece('core', core)
    for kind, name, argv in (('mesa', mesa, ()), ('frontend', frontend, (mesa, core, PROFILE))):
        if name in missing:
            log(f'building {kind} {name} in the VM')
            stage_sources(FRONTEND, frontend_rev, f'{STORE}/src/{name}', ('gpu-server', 'deps', 'common', 'env', 'compositor'))
            # the pinned archives this machine already has; deps/sources.py checks their hashes and fetches the rest
            archives = [p for p in (FRONTEND / '.cache/deps').glob('*') if p.name.startswith(('mesa-', 'pacbrew-mesa-', 'virglrenderer-', 'wlroots-', 'wayland-'))]
            if archives:
                kvm(f'mkdir -p {STORE}/src/{name}/.cache/deps')
                run(['rsync', '-a', *map(str, archives), f'{HOST}:{STORE}/src/{name}/.cache/deps/'], timeout=900)
            kvm(f'rsync -a --delete -e {shlex.quote(HOST_TO_VM)} {STORE}/src/{name}/ root@127.0.0.1:{TB}/src/{name}/ && rm -rf {STORE}/src/{name}',
                timeout=1200)
            piece(kind, name, *argv)


# On a busy kvmhost one allocation over 10 ms makes the core take the rest of the guest's memory in single 4 KiB pages, which gpud, built as for
# the console, refuses. The console never runs this code (its guest memory is given to it whole).
CORE_EDIT = "sed -i 's/^#define RAM_SLOW_NS .*/#define RAM_SLOW_NS 60000000000ull/' core/host/host_mem.c && grep -q 'RAM_SLOW_NS 60000000000ull' core/host/host_mem.c"


def digest(*texts):
    return hashlib.sha256('\0'.join(texts).encode()).hexdigest()[:8]


NOT_BUILT = ('testbed', 'docs', 'tests', '.github', '.gitignore', 'AGENTS.md', 'README.md', 'PLAN.md')


def bed_id():
    """The test bed's own code that is compiled into the frontend's pieces."""
    files = (p for folder in ('bed', 'layer') for p in sorted((HERE / folder).rglob('*')) if p.is_file())
    return digest(*(part for p in files for part in (str(p.relative_to(HERE)), p.read_text())), (HERE / 'vm/compositor.py').read_text(), (HERE / 'vm/pieces.sh').read_text())


PACKAGES = ('ca_root_nss meson ninja pkgconf python3 py312-pyyaml vulkan-headers vulkan-loader libdrm libepoxy libepoll-shim mesa-libs mesa-dri git gmake '
            'llvm19 py312-mako py312-packaging glslang bison libelf libX11 libxcb libXext libXfixes libXxf86vm libxshmfence libXrandr libXdamage xorgproto '
            'wayland wayland-protocols libxkbcommon pixman xkeyboard-config evdev-proto pulseaudio e2fsprogs')


def vm_up(mib, cpus=VM_CPUS, disks=True):
    base = f'{STORE}/freebsd-{digest(PACKAGES)}.qcow2'
    if kvm(f'test -f {base}', check=False).returncode:
        log('making the FreeBSD base with its packages (once)')
        harness('reset', timeout=300)
        harness('up', '--tier', '14', '--mem-mib', '4096', '--smp', str(VM_CPUS), '--timeout', '300')
        vm(f'env ASSUME_ALWAYS_YES=yes pkg install -y {PACKAGES} && pkg clean -ay && sync', timeout=3000)
        vm('shutdown -p now', check=False)          # the harness's `down` pulls the plug
        kvm(f'for i in $(seq 60); do kill -0 $(cat /root/klkl/slot{SLOT}/qemu.pid) 2>/dev/null || exit 0; sleep 1; done; exit 1')
        harness('down', timeout=300)
        kvm(f'cp --sparse=always /root/klkl/slot{SLOT}/disk.qcow2 {base}.new && chmod 444 {base}.new && mv {base}.new {base}', timeout=600)
    harness('reset', timeout=300)
    log(f'starting the VM: slot {SLOT}, {mib} MiB, {cpus} CPUs')
    data = ('--data-disk', f'{STORE}/image/bazzite.raw', *fast_disks(mib), '--usb-stick', f'{STORE}/stick{SLOT}.img') if disks else ()
    try:
        harness('up', '--tier', '14', '--mem-mib', str(mib), '--smp', str(cpus), '--timeout', '300', '--base-image', base, *data)
    except Broken as error:
        raise NoRoom(str(error)) if re.search(NO_ROOM, str(error)) else error


def vm_gone():
    harness('reset', timeout=300)
    kvm(f'rm -rf /dev/shm/dgate-slot{SLOT} {STORE}/upper{SLOT}.raw')


def game_disk():
    """The game's files on a disk of their own (vm/game_load.c files), and a USB stick with something on it: made once."""
    disk = f'{STORE}/image/game-files.raw'
    if kvm(f'test -f {disk} && test -f {STORE}/stick{SLOT}.img', check=False).returncode:
        kvm(f'set -e; cd {STORE}; test -f stick{SLOT}.img || head -c 64M /dev/urandom > stick{SLOT}.img; test -f {disk} && exit 0; rm -rf game-files; mkdir game-files; '
            f'gcc -O2 -x c -o game_load.once - -ldl -lpthread; ./game_load.once files game-files 2048; mke2fs -q -t ext4 -d game-files {disk}.new 2304M; '
            f'chmod 444 {disk}.new; mv {disk}.new {disk}; rm -rf game-files game_load.once', input=(HERE / 'vm/game_load.c').read_text(), timeout=900)
    return disk


STEAMCMD = f'podman run --rm -v {STORE}/proton:/proton docker.io/steamcmd/steamcmd:latest +@sSteamCmdForcePlatformType linux'
RUNTIME = 'https://repo.steampowered.com/steamrt4/images'


def make_proton():
    """A disk with Proton Experimental and its container as Steam has them now, in the folders Steam puts them in. Steam gives Experimental to everybody, Proton
    11.0 only to an account. The container is the one Valve publishes for its depot."""
    kvm(f'''set -e; mkdir -p {STORE}/proton; cd {STORE}/proton
{STEAMCMD} +force_install_dir '/proton/Proton - Experimental' +login anonymous +app_update 1493710 validate +quit > steam.log 2>&1 || {{ tail -5 steam.log; exit 1; }}
grep -q 'fully installed' steam.log
v=$(curl -fsSL {RUNTIME}/latest-container-runtime-depot.txt | tr -d '\\n'); curl -fsSL -o runtime.tar.xz {RUNTIME}/$v/SteamLinuxRuntime_4.tar.xz
curl -fsSL {RUNTIME}/$v/SHA256SUMS | sed -n 's/ [ *]SteamLinuxRuntime_4.tar.xz$/  runtime.tar.xz/p' | sha256sum -c > /dev/null
rm -rf SteamLinuxRuntime_4 disk; tar -xf runtime.tar.xz; rm runtime.tar.xz; mkdir disk; cp -al 'Proton - Experimental' SteamLinuxRuntime_4 disk/
chown -Rh 1000:1000 disk; mke2fs -q -t ext4 -O ^has_journal -d disk {STORE}/image/proton.raw.new $(($(du -sm disk | cut -f1) * 11 / 10 + 200))M
rm -rf disk; chmod 444 {STORE}/image/proton.raw.new; mv {STORE}/image/proton.raw.new {STORE}/image/proton.raw''', timeout=3600)
    log('on the disk: ' + ', '.join(kvm(f"cd {STORE}/proton; cat */version; echo SteamLinuxRuntime_4 $(sed -n 's/^depot\\t//p' SteamLinuxRuntime_4/VERSIONS.txt)").stdout.split('\n')))


def fast_disks(vm_mib):
    """Disks nearer to the console's: kvmhost's own turn, so a page took milliseconds that the console's drive has in 0.1 ms. The game's files and the
    swap disk are in memory (only what is written: 4 GiB of swap in this run); what the guest writes to its root goes to a file, past kvmhost's memory, and
    an fsync waits for no disk."""
    ram, files, proton = f'/dev/shm/dgate-slot{SLOT}', game_disk(), f'{STORE}/image/proton.raw'
    if kvm(f'test -f {proton}', check=False).returncode:
        raise Broken('there is no disk with Proton on kvmhost yet: run `testbed/desktop/check.py proton` once')
    kvm(f'rm -rf {ram}; mkdir {ram} && cp {files} {ram}/game-files.raw && truncate -s 8G {ram}/swap.raw && rm -f {STORE}/upper{SLOT}.raw && '
        f'truncate -s $(stat -c %s {STORE}/image/bazzite.raw) {STORE}/upper{SLOT}.raw', timeout=300)
    return '--data-disk', f'{ram}/game-files.raw', '--data-disk', proton, '--scratch-disk', f'{ram}/swap.raw', '--scratch-disk', f'{STORE}/upper{SLOT}.raw'


NO_ROOM = 'insufficient free memory|another big VM|VM RAM budget exceeded'         # what scripts/kvm-kmod/remote.py says when a VM doesn't fit


def no_room(vm_mib, room_mib, files_mib):
    """Why this slot's VM doesn't fit on kvmhost now, or ''. What an earlier run of this slot left behind goes before ours starts, so it counts as free."""
    left = int(kvm(f'du -sm /dev/shm/dgate-slot{SLOT} 2>/dev/null | cut -f 1').stdout or 0)
    try:
        harness('room', '--mem-mib', str(vm_mib), f'--beside-mib={files_mib - left}', f'--free-mib={room_mib - left}')
    except Broken as error:
        if not re.search(NO_ROOM, str(error)):
            raise
        return str(error)
    return ''


# TAKE LOCK...: all of these locks or none. While one is busy it waits in that one's queue and holds no other, so the short jobs go on. Where two are always
# busy by turns that never ends, so ten minutes after its first try it keeps what it gets, for ten minutes at most: then it may be waiting for somebody who
# waits for it. Gives all but the first back when it is sent a line, and those too when its input ends.
TAKE = r'''cd /root/lanes || exit; n=$# wait=1 tried= i=0
for lock; do i=$((i + 1)); eval "exec $((20 + i))>> $lock.lock"; done
drop() { for ((i = 1; i <= n; i++)); do flock -u $((20 + i)); done; }
all() {
    if [ "$tried" ] && ((SECONDS - tried > ${TAKE_PATIENCE:-600})); then
        tried=$SECONDS
        for ((i = 1; i <= n; i++)); do flock -w $((tried + 601 - SECONDS)) $((20 + i)) || return; done
        return 0
    fi
    flock $((20 + wait)); tried=${tried:-$SECONDS}
    for ((i = 1; i <= n; i++)); do ((i == wait)) || flock -n $((20 + i)) || { wait=$i; return 1; }; done
}
until all; do drop; done
echo got; read -r && for ((i = 2; i <= n; i++)); do flock -u $((20 + i)); done; cat > /dev/null'''


def take(names, vm_mib, room_mib, files_mib, start):
    """Waits until the VM fits, takes the locks NAMES in /root/lanes together and calls start(), which starts it. When the memory went to somebody else
    meanwhile it gives everything back and waits again. Returns the process that holds the locks until it ends. The checks do this one after the other."""
    turn = hold('its turn', f'flock /root/lanes/{names[0]}.turn.lock')
    try:
        while True:
            noted = ''
            while why := no_room(vm_mib, room_mib, files_mib):
                if not noted:
                    log(f'waiting for memory on {HOST}, without a lock: {why}')
                noted = why
                time.sleep(10)
            # while this waits for the locks of the VMs beside it, no new one of those starts (vm-place.sh)
            first = hold('the place before other VMs', 'flock /root/lanes/first.lock') if 'small' in names else None
            try:
                locks = hold(f'the locks {", ".join(names)}', f'bash -c {shlex.quote(TAKE)} take {" ".join(names)}', then='')
            finally:
                if first:
                    first.terminate()
            try:
                if not (why := no_room(vm_mib, room_mib, files_mib)):
                    start()
                    return locks
            except NoRoom as error:
                why = str(error)
                vm_gone()
            except BaseException:
                vm_gone()
                locks.terminate()
                raise
            log(f'the locks go back, the memory is gone: {why}')
            locks.terminate()
    finally:
        turn.terminate()


def hold(what, command, then=" sh -c 'echo got; cat > /dev/null'"):
    """Runs `command COMMAND...` on kvmhost, which holds something for as long as its command runs: until the returned process ends."""
    holder = subprocess.Popen(['ssh', '-o', 'BatchMode=yes', '-o', 'ServerAliveInterval=15', HOST, command + then],
                              stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True)
    note = threading.Timer(3, log, (f'waiting for {what} on {HOST}',))
    note.start()
    got = holder.stdout.readline().strip()
    note.cancel()
    if got != 'got':
        raise Broken(f'{what}: not on {HOST}')
    return holder


# From its start until the desktop's programs are back the session has kvmhost to itself: with builds beside it on the same cores everything in it took twice as
# long, and Steam's update window up to 4.9 s instead of 20 ms. The builds stand still meanwhile (build-place.sh puts them all in one slice). Whatever happens
# here, they go on when this ends.
ALONE = """slice=/sys/fs/cgroup/build.slice/cgroup.freeze
systemctl start build.slice; trap 'echo 0 > $slice' EXIT; echo 1 > $slice; timeout 1800 "$@\""""


class Alone:
    """Stops the builds, and measures how alone the session was."""

    def __init__(self):
        self.holder, self.before = hold('the builds to stand still', f'bash -c {shlex.quote(ALONE)} alone'), self.used()

    @staticmethod
    def used():
        """Seconds: now, CPU time of the whole machine, of everything on kvmhost (a container on it) and of the session's VM, time in which somebody waited for a CPU."""
        said = kvm(f"date +%s.%N; grep '^cpu ' /proc/stat; grep usage_usec /sys/fs/cgroup/cpu.stat; cut -d ')' -f 2 /proc/$(cat /root/klkl/slot{SLOT}/qemu.pid)/stat; "
                   "grep some /proc/pressure/cpu").stdout.splitlines()
        machine, session = [int(n) for n in said[1].split()[1:9]], [int(n) for n in said[3].split()[11:13]]
        return float(said[0]), (sum(machine) - machine[3] - machine[4]) / 100, int(said[2].split()[1]) / 1e6, sum(session) / 100, int(said[4].split('total=')[1]) / 1e6

    def end(self):
        wall, machine, kvmhost, session, waited = (b - a for a, b in zip(self.before, self.used()))
        self.holder.terminate()
        return {'seconds': round(wall), 'others_cpus': round((kvmhost - session) / wall, 2), 'outside_cpus': round((machine - kvmhost) / wall, 2), 'waited_percent': round(100 * waited / wall, 2)}


# Four times a second, for how many ms the VM's threads were ready to run and had no CPU: `worst_ms` one of them, `waited_ms` all, `ran_ms` what they got.
WAITS = """import json, os, sys, time
tasks = '/proc/%s/task/' % open(sys.argv[1]).read().strip()
def read():
    seen = {}
    for task in os.listdir(tasks):
        try: seen[task] = [int(n) / 1e6 for n in open(tasks + task + '/schedstat').read().split()[:2]]
        except OSError: pass
    return seen
old = read()
while True:
    time.sleep(0.25)
    new = read()
    both = [(new[t][0] - old[t][0], new[t][1] - old[t][1]) for t in new if t in old]
    print(json.dumps({'t': round(time.time() + float(sys.argv[2]), 2), 'worst_ms': round(max(w for _, w in both)), 'waited_ms': round(sum(w for _, w in both)),
                      'ran_ms': round(sum(r for r, _ in both))}), flush=True)
    old = new"""


def record_waits(path):
    """Writes WAITS to a file, in the VM's time, until the returned process ends."""
    now = "python3 -c 'import time; print(time.time())'"
    before, inside, after = map(float, kvm(f'{now}; {HOST_TO_VM} root@127.0.0.1 {shlex.quote(now)}; {now}').stdout.split())
    with open(path, 'w') as out:
        return subprocess.Popen(['ssh', '-o', 'BatchMode=yes', HOST, f'python3 -c {shlex.quote(WAITS)} /root/klkl/slot{SLOT}/qemu.pid {inside - (before + after) / 2:.3f}'],
                                stdin=subprocess.DEVNULL, stdout=out, stderr=subprocess.DEVNULL)


def idle_cpus():
    """How many of kvmhost's CPUs did nothing during three seconds, or only builds, which give way (build-place.sh)."""
    a, b = ([int(n) for n in line.split()[1:9]] for line in kvm("grep '^cpu ' /proc/stat; sleep 3; grep '^cpu ' /proc/stat").stdout.splitlines())
    spent = [y - x for x, y in zip(a, b)]
    return (spent[1] + spent[3] + spent[4]) / sum(spent) * int(kvm('nproc').stdout)


def wait_for_cpus():
    """A session that shares its CPUs is slow enough to look broken: it starts when they are free."""
    for attempt in range(6):
        idle = idle_cpus()
        if idle >= GUEST_CPUS:
            return
        if not attempt:
            log(f'waiting for {GUEST_CPUS} idle CPUs on {HOST}, {idle:.1f} now')
        time.sleep(30)
    log(f'going on with {idle:.1f} idle CPUs: a FAIL for slowness may be the host')


def bazzite_boot(deployment):
    """The ostree argument and early mounts of the installed deployment, as the console's launcher makes them (scripts/core-bazzite.py)."""
    spec = importlib.util.spec_from_file_location('core_bazzite', TREE / 'scripts/core-bazzite.py')
    bazzite = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(bazzite)
    stateroot = deployment['root'].split('/deploy/')[1].split('/')[0]
    return bazzite.recipe({'profile': 'bazzite', 'boot': {'method': 'ostree', 'root': deployment['root'], 'var': f'/ostree/deploy/{stateroot}/var',
                                                          'options': deployment['ostree']}})


def make_image():
    """Installs Bazzite on kvmhost with the InnerOS installer: about 35 minutes, once."""
    images = Path(os.environ.get('TB_IMAGES') or Path.home() / 'inneros/InnerOS-Images')
    stage_sources(images, 'HEAD', f'{STORE}/images-repo')
    with subprocess.Popen(['gh', 'release', 'download', '--repo', 'netham45/InnerOS-Images', '--pattern', 'provisioner.squashfs', '--output', '-'],
                          stdout=subprocess.PIPE) as release:
        subprocess.run(['ssh', '-o', 'BatchMode=yes', HOST, f'cat > {STORE}/provisioner.squashfs'], stdin=release.stdout, check=True, timeout=900)
    kvm(f'cat > {STORE}/image.sh', input=(HERE / 'image.sh').read_text())
    kvm(f'cd {STORE} && bash image.sh install images-repo {STORE}/provisioner.squashfs > image.log 2>&1 && bash image.sh first-boot >> image.log 2>&1; '
        f'rc=$?; tail -20 image.log; rm -rf images-repo provisioner.squashfs install; exit $rc', timeout=7200)


# ---- one session --------------------------------------------------------------------------------------------------------
def session(core, frontend, usbipd, a, parts, beside):
    """beside() is called when others may work beside it again."""
    deployment = json.loads(kvm(f'cat {STORE}/image/deployment.json').stdout)
    ostree, mounts = bazzite_boot(deployment)
    config = {'pin_helper': git(LAUNCHER, 'show', f'{a.launcher}:manager/src/pin-helper.sh'), 'core': core, 'frontend': frontend, 'usbipd': usbipd, 'parts': list(parts), 'game': json.loads(os.environ.get('TB_GAME') or '{}'), 'pads': '"--pad-input"' in git(ROOT, 'show', f'{a.core}:tools/lklctl/lklctl.c'), 'guest_mib': GUEST_MIB, 'host_mib': HOST_MIB, 'guest_cpus': GUEST_CPUS,
              'display': a.display, 'small': a.small, 'mounts': mounts, 'baseline': json.loads((HERE / 'game-baseline.json').read_text()),
              'stick_sha256': kvm(f'sha256sum < {STORE}/stick{SLOT}.img').stdout.split()[0], 'home_on_disk': deployment['root'].split('/deploy/')[0] + '/deploy/' +
              deployment['root'].split('/deploy/')[1].split('/')[0] + '/var/home/bazzite',
              'cmdline': f'loglevel=7 printk.devkmsg=on console=ttyLKL0 {ostree} zswap.enabled=0'}
    out = ROOT / 'testbed/artifacts/desktop' / f'{time.strftime("%Y%m%dT%H%M%S")}-{a.label}'
    out.mkdir(parents=True)
    (out / 'config.json').write_text(json.dumps({**config, 'frontend_rev': a.frontend, 'core_rev': a.core, 'usbipd_rev': a.usbipd, 'testbed_rev': BED_REV}, indent=1))
    remote = f'{TB}/runs/session'
    vm(f'rm -rf {remote} && mkdir -p {remote} && cat > {remote}/config.json', input=json.dumps(config))
    kvm(f'{HOST_TO_VM} root@127.0.0.1 "umask 077; cat > /root/guest_key" < {STORE}/image/guest_key')
    for program in ('gpu_pick', 'gpu_killed', 'game_load', 'shader_rebuild'):         # Linux programs for the guest: built on kvmhost
        tool = f'{STORE}/{program}-slot{SLOT}'
        kvm(f'gcc -O2 -x c -o {tool} - -ldl -lpthread && {HOST_TO_VM} root@127.0.0.1 "cat > /root/{program}" < {tool}; r=$?; rm -f {tool}; exit $r',
            input=(HERE / f'vm/{program}.c').read_text())
    windows = HERE / 'proton'                                       # Windows programs: with its mingw-w64
    build = f'{STORE}/windows-slot{SLOT}'
    kvm(f'rm -rf {build}; mkdir {build}')
    run(['scp', '-q', *map(str, sorted(windows.glob('*.[ch]'))), *(str(TREE / f'fixtures/wineapps/{name}.c') for name in ('wine_reads', 'wine_protection')),
         str(HERE / 'vm/copy_count.c'), f'{HOST}:{build}/'])
    kvm(f'''set -e; cd {build}; cc='x86_64-w64-mingw32-gcc -O2 -Wall'
$cc -o Borderlands4.exe d3d12_start.c -ld3d12 -ldxgi -ldxguid -luuid -luser32; $cc -o d3d11_start.exe d3d11_start.c -ld3d11 -ldxgi -ldxguid -luuid -luser32
for p in pad_start wine_reads wine_protection; do $cc -o $p.exe $p.c; done; gcc -O2 -Wall -shared -fPIC -fvisibility=hidden -o copy_count.so copy_count.c
tar -cf - *.exe copy_count.so | {HOST_TO_VM} root@127.0.0.1 'rm -rf /root/windows; mkdir /root/windows; tar -C /root/windows -xf -'; rm -rf {build}''')
    log(f'the run: {", ".join(parts)}')
    alone, host, waits = Alone() if TIMED & set(parts) else None, {}, record_waits(out / 'host-waits.jsonl')
    with subprocess.Popen([*VM_SSH, 'root@127.0.0.1', f'python3 {TB}/testbed/desktop/vm/run.py {remote}/config.json {remote}'],
                          stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True) as proc:
        # SIGINT: it saves the evidence and stops the guest
        overrun = threading.Timer(a.limit, vm, ('pkill -INT -f desktop/vm/run.py',), {'check': False})
        overrun.start()
        with open(out / 'drive.log', 'w') as log_file:
            for line in proc.stdout:
                log_file.write(line)
                if line.startswith('{"row"'):
                    row = json.loads(line)
                    log(f"{SHOWN[word(row['passed'])]} {RULES[row['row']]}: {row['seen'][:300]}")
                    if alone and row['row'] == 'programs_back':
                        host, alone = alone.end(), None
                        beside()
                elif line.startswith('{"proton"'):
                    log('     Proton: ' + line.strip())
                elif line.startswith('{'):
                    row = json.loads(line)
                    log(f"     {row['n']:3} {row['step']}: " + ('NO CHANGE' if row.get('stopped') else f"{row.get('changed_s', '-')} s"))
                elif line.startswith(('DEAD', 'Traceback')):
                    log(' ', line.strip())
        overrun.cancel()
        if alone:
            host = alone.end()
    waits.terminate()
    (out / 'host.json').write_text(json.dumps(host))
    run(['rsync', '-a', '--exclude=*.img', '--exclude=*.core', '-e', shlex.join(VM_SSH), f'root@127.0.0.1:{remote}/', f'{out}/'], timeout=600)
    return out


# ---- the verdict: only from what the product and the desktop already print ---------------------------------------------------
def jsonl(path):
    return [json.loads(line) for line in path.read_text().splitlines() if line.startswith('{')] if path.exists() else []


def software_driver_compiles(stacks):
    """The one standstill that is the test bed's own: LLVM compiles a shader inside a submission to lavapipe, for up to 10 s, and what was submitted and
    everything that needs the queue's lock waits. The console has no lavapipe."""
    return any('lvp_queue_submit' in thread and 'libLLVM' in thread and re.search(r'gallivm_|_compile_cb', thread) for thread in re.split(r'\n(?=\s*\*? ?thread #\d+)', stacks))


def old_frames(text):
    """What the display showed, picture by picture (stamps.log, written by bed/sony.c): the numbers the test programs drew on their frames. Each program counts up,
    so a number below the highest one shown so far is an old frame, and one that changes while its picture is on the screen was shown before it was drawn.
    Returns [time, program, number, the highest before, what] of each fault, and [time, program] of every number read."""
    highest, faults, read = {}, [], []
    for line in text.splitlines():
        what, at, _, slot, *strips = line.split()
        largest = {}                            # a program's window can be on the picture twice, small in the overview or the task bar
        for strip in strips:
            program, _, rest = strip.partition(':')
            if rest:
                number, place = rest.split('@')
                largest[program] = max(largest.get(program, (0, 0)), (int(place.split(',')[2]), int(number)))
        for program, (_, number) in largest.items():
            read.append((float(at), program))
            before = highest.get(program, -1)
            if number < before:
                faults.append([float(at), program, number, before, f'{what} from {"our" if int(slot) < 3 else "a guest"} buffer {slot}'])
            elif what == 'changed' and number > before:
                faults.append([float(at), program, number, before, f'drawn while buffer {slot} was on the screen'])
                continue                        # one fault: the pictures after it are not older than those shown before it
            highest[program] = max(before, number)
    return faults, read


SHOWN = {'pass': 'ok  ', 'fail': 'FAIL', 'not run': 'NOT RUN'}


def word(passed):
    """None: the rule isn't ready, its part ran without a verdict. It neither passes nor fails a check, and every result names it."""
    return 'not run' if passed is None else 'pass' if passed else 'fail'


def judge(out):
    out = Path(out)
    text = lambda name: (out / name).read_text(errors='replace') if (out / name).exists() else ''
    outcome, steps, stats = json.loads(text('outcome.json') or '{}'), jsonl(out / 'steps.jsonl'), jsonl(out / 'stats.jsonl')
    ring, gpud, journal = text('core-ring.log'), text('gpud.log'), text('guest-journal.txt')
    if not steps and not text('rows.json'):
        raise Broken(f'the guest never came up: {outcome.get("dead", "no outcome")}; see {out}')
    if not outcome:
        outcome = {'dead': 'it was cut off'}
    if 'llvmpipe_clear_sample_functions_cache' in text('compositor-backtrace.txt').split('thread backtrace all')[0]:
        raise Broken(f'the software Vulkan driver crashed (a lock missing in llvmpipe, which the console does not use): run it again; see {out}')
    checks = json.loads(text('rows.json') or '{}')

    def check(name, bad, seen):
        checks[name] = {'passed': not bad, 'seen': seen}

    gpu = [r for r in stats if r['gpu']]
    refused = {m[0]: 0 for m in re.findall(r'gpu err window ms=\d+ cmd=(0x[0-9a-f]+) count=(\d+)', ring)}
    for cmd, count in re.findall(r'gpu err window ms=\d+ cmd=(0x[0-9a-f]+) count=(\d+)', ring):
        refused[cmd] += int(count)
    creates = {c: n for c, n in refused.items() if c in ('0x101', '0x10c', '0x204', '0xf02', '0xf03')}
    check('buffers_refused', creates, f'refused creates {creates or 0}; other failed commands { {c: n for c, n in refused.items() if c not in creates} or 0}')
    # each refusal has its line in the guest's kernel log with the program and the reason; the core counts them in windows, which also cover a lost line
    for name, cmd in ('submissions_refused', '0x207'), ('pictures_refused', '0x104'):
        lost = re.findall(rf'\[ *([\d.]+)\] \S+ \*ERROR\* response 0x[0-9a-f]+ \(command {cmd}\) from pid \d+ (\([^\n]*)', ring)
        check(name, lost or refused.get(cmd), f'{max(len(lost), refused.get(cmd, 0))} refused' + (f', first at {lost[0][0]} s: {lost[0][1][:120]}' if lost else ''))
    skipped = re.findall(r'context error reported[^\n]*|context \d+: \w+ at dword \d+ of \d+ failed[^\n]*', gpud)
    check('gl_commands', skipped, f'{len(skipped)} errors' + (f', first: {skipped[0][:120]}' if skipped else ''))
    fb = re.findall(r'Invalid framebuffer status[^\n]*|Framebuffer incomplete[^\n]*|GL_FRAMEBUFFER_UNSUPPORTED|GL_OUT_OF_MEMORY[^\n]*', journal)
    check('framebuffers', fb, f'{len(fb)} lines' + (f', first: {fb[0][:120]}' if fb else ''))

    # cursor commands are answered without the response counters (do_cursor in core/dev/dev_gpu_scanout.c)
    behind = lambda g: g['requests'] - g['resp_ok'] - g['resp_err'] - g['cursor_requests']
    still, begin = [], None                 # [from, to]: requests waited and none came back between two samples
    for before, after in zip(gpu, gpu[1:]):
        if behind(after['gpu']) > 0 and behind(before['gpu']) > 0 and after['gpu']['resp_ok'] == before['gpu']['resp_ok']:
            begin = begin or before['t']
            if still and still[-1][0] == begin:
                still[-1][1] = after['t']
            else:
                still.append([begin, after['t']])
        else:
            begin = None
    recorded = sorted((float(t.split('\n', 1)[0]), t) for t in (f.read_text(errors='replace') for f in out.glob('standstill-*.txt')))
    long = [(a, b) for a, b in still if b - a >= 3]            # samples come every second
    looks = [[(at, text) for at, text in recorded if a <= at <= b] for a, b in long]           # until its end, and every one says so
    excused = [(a, b) for (a, b), n in zip(long, looks) if n and n[-1][0] >= b - 3 and all(software_driver_compiles(text) for _, text in n)]
    check('queue_moves', len(excused) < len(long),
          f'longest standstill with requests waiting {max((b - a for a, b in still), default=0):.0f} s, most requests waiting '
          f'{max((behind(r["gpu"]) for r in gpu), default=None)}; {len(long)} of 3 s or more, {len(excused)} of them the software driver compiling a '
          f'shader (its stacks say so)')
    if 'game_changes' in checks:
        # The CPU draws the desktop here. With a game that takes next to no memory (300 MiB, run 20261225T070030-control-nomem) 101 frames came more than
        # 100 ms after the one before: up to 2.2 s while KWin zooms, changes the mode or shows the overview, up to 245 ms otherwise. So nothing can be said
        # about frames during those steps, and what counts as ours otherwise is twice the 245 ms. Going fullscreen is drawn by the CPU, too, until the
        # display takes the game's pictures directly: up to 348 ms with memory to spare (20261225T185336-control-room), so twice that there.
        end = next((r for r in jsonl(out / 'play.jsonl') if 'end' in r), {})
        at_step = {s['step']: s['t'] for s in steps}
        drawn = (at_step.get('cursor', float('inf')), at_step.get('close the overview', 0) + 3)
        late = end.get('late', [])                  # [when, ms, the part of the frame that took longest, its ms]
        apart = [f for f in late if not (f[0] + f[1] / 1000 > drawn[0] and f[0] < drawn[1]) and not any(a - 1.5 <= f[0] and f[0] + f[1] / 1000 <= b + 1.5 for a, b in excused)]
        switched = json.loads(checks.get('game_window', {}).get('seen') or '{}').get('placed_at', [0, 0])[1]
        ours = [f for f in apart if f[1] > (700 if switched <= f[0] <= switched + 10 else 500)]
        row = checks['game_changes']
        row['passed'] = row['passed'] and 'late' in end and not ours
        row['seen'] += (f'; frames over 500 ms late (700 while it goes fullscreen) outside the desktop steps: {len(ours)} {ours[:6]}; over 100 ms: {len(apart)}, during the steps: {len(late) - len(apart)}, '
                        f'more than the list has: {end.get("late_frames", 0) - len(late)}')
    # A freed resource's proofs are asked one at a time per connection, so a burst of frees queues for 5 to 15 s on this slow GPU (measured: up to
    # 13 s in the queue, under 1 s for one proof); the code has no limit of its own. What is held longer, or at the end, isn't in that queue.
    longest = {}
    for res, ms in re.findall(r'gpu retire proof still waiting kind=\d+ res=(\d+) waited_ms=(\d+)', ring):
        longest[res] = max(longest.get(res, 0), int(ms))
    leaked = sum(ms >= 30000 for ms in longest.values())
    at_end = ring[steps[-1].get('ring', len(ring)):] if steps else ''
    at_end = len(set(re.findall(r'still waiting kind=\d+ res=(\d+)', at_end[:m.start()] if (m := re.search(r'Stopping|Reached target .*(?:hutdown|ower)', at_end)) else at_end)))
    # gpud logs the shape of most resources: a buffer's width is its bytes, a texture counts 4 bytes a pixel
    shape = {m[0]: int(m[2]) * (1 if m[1] == '0' else 4 * int(m[3])) for m in
             re.findall(r'res create id=(\d+) serial=\d+ target=(\d+) fmt=\d+ (\d+)x(\d+)', gpud)}
    known = [shape[r] for r in longest if r in shape]
    check('memory_freed', leaked or at_end, f'{leaked} held for 30 s or more, {at_end} at the end; slow (5 s or more): {len(longest)}, '
          f'longest {max(longest.values(), default=0) / 1000:.0f} s, {sum(known) >> 20} MiB in the {len(known)} of known size')
    stopped = [f"{s['n']} {s['step']}" for s in steps if s.get('stopped')]
    failed = [f"{s['n']} {s['step']}: {s['result']}" for s in steps if s.get('result', '').startswith('NOT STARTED')]
    check('picture', stopped or failed or outcome.get('dead'), f'{len(stopped)} of {len(steps)} steps without a change: {stopped[:6]}, not started: {failed[:4]}'
          + (f"; the session died: {outcome['dead']}" if outcome.get('dead') else ''))
    hidden = [f"{s['n']} {s['step']}" for s in steps if s['step'].startswith('cursor') and s.get('result') != 'cursor shown']
    check('cursor', hidden, f'missing in {len(hidden)} of {sum(s["step"].startswith("cursor") for s in steps)} looks: {hidden[:6]}')
    if (out / 'frames.json').exists():
        # its own part, and the game's window all through the levels and the desktop steps; every session of the run is a file
        shown = [old_frames(log.read_text()) for log in sorted(out.glob('**/stamps.log'))]
        faults, read = ([entry for session in shown for entry in session[n]] for n in (0, 1))
        numbers = {what: sum(start <= at <= end for at, _ in read) for what, start, end in json.loads(text('frames.json'))}
        blind = [what for what, n in numbers.items() if n < 10]
        # When an X11 window changes its size, stock Xwayland gives its program all buffers back at once, also the one still on the screen (xwl_present_flips_stop):
        # it may draw into that one, once for each change. The core answered no frame early there (run 20261227T214403-q-cost-1).
        resized = [(start, end) for what, start, end in json.loads(text('frames.json')) if 'X11' in what or what.startswith('fullscreen, ')]
        xwayland = [f for start, end in resized for f in [f for f in faults if 'drawn while' in f[4] and start <= f[0] <= end][:1]]
        faults = [f for f in faults if f not in xwayland]
        check('stale_frame', faults or blind, f'{len(faults)} old frames in {len(read)} numbers read' + (f', first: {faults[:4]}' if faults else '') +
              (f"; {len(xwayland)} drawn on the screen by Xwayland's early release when a window changed its size" if xwayland else '') +
              (f'; nothing to judge in: {blind}' if blind else f'; at least {min(numbers.values())} in each of {len(numbers)} ways to show them'))
    dumps = [line for line in text('guest-coredumps.txt').splitlines() if re.search(r'SIG[A-Z]+', line)]
    crashes = re.findall(r'GPU process exited unexpectedly[^\n]*|context lost via Skia OOM|Renderer process crashed[^\n]*', journal)
    restarted = {name for a, b in zip(steps, steps[1:]) for name in a['pids'] if b['pids'] and b['pids'].get(name) != a['pids'][name]
                 and name != 'Xwayland'}
    killed = re.findall(r'[^\n]*(?:Out of memory: Killed|oom-kill:)[^\n]*', ring)
    gone = outcome.get('compositor_alive') is False
    check('crashes', dumps or crashes or restarted or killed or gone, f'{len(killed)} killed for memory, compositor {"GONE" if gone else "alive"}, {len(dumps)} core dumps, {len(crashes)} browser GPU failures, restarted: {sorted(restarted) or "none"}'
          + (f'; first: {(dumps + crashes)[0][:140]}' if dumps or crashes else ''))
    check('kernel_quiet', (bad := re.findall(r'BUG: [^\n]*|Oops[^\n]*|blocked for more than (?:[3-9]\d|\d{3,}) seconds[^\n]*|Kernel panic[^\n]*|core DEAD[^\n]*', ring)),
          f'{len(bad)} lines' + (f', first: {bad[0][:140]}' if bad else ''))
    # how long the VM had to wait for kvmhost's CPUs while a rule was measured
    waits = jsonl(out / 'host-waits.jsonl')
    for c in checks.values():
        if 'time' in c and (during := [w for w in waits if c['time'][0] <= w['t'] <= c['time'][1] + 0.25]):
            waited, ran = (sum(w[key] for w in during) for key in ('waited_ms', 'ran_ms'))
            c['host'] = {'waited_percent': round(100 * waited / max(waited + ran, 1), 2), 'worst_ms': max(w['worst_ms'] for w in during)}
    # what the compositor with gpud in it holds, from its own log: at rest, halfway, and with everything closed
    rss = [int(kb) >> 10 for kb in re.findall(r'fe: beacon seq=\d+ up_ms=\d+ rss_kb=(\d+)', gpud)]
    first, last = (next((i for i, r in enumerate(stats) if r['t'] >= s['t']), 0) / max(len(stats), 1) for s in ((steps[0], steps[-1]) if steps else ({'t': 0}, {'t': 0})))
    memory = [rss[min(int(len(rss) * at), len(rss) - 1)] for at in (first, (first + last) / 2, last)] if rss else []
    verdict = {'broken': outcome.get('broken', ''), 'compositor_mib': memory, 'passed': all(c['passed'] is not False for c in checks.values()), 'steps': len(steps), 'seconds': outcome.get('seconds'),
               'checks': {name: checks[name] for name in RULES if name in checks}}
    (out / 'verdict.json').write_text(json.dumps(verdict, indent=1))
    return verdict


def show(verdict, out):
    for name, c in verdict['checks'].items():
        print(f"{SHOWN[word(c['passed'])]} {RULES[name]}: {c['seen']}" + (f" [the VM waited for CPUs: {c['host']['waited_percent']} %, at once {c['host']['worst_ms']} ms]" if 'host' in c else ''))
    print(f"     compositor with gpud: {' MiB, '.join(map(str, verdict['compositor_mib']))} MiB resident at rest, halfway and at the end")
    print(f"\n{'PASS' if verdict['passed'] else 'FAIL'}: {verdict['steps']} steps in {verdict['seconds']} s; evidence in {out}")
    host = Path(out) / 'host.json'
    if host.exists() and (others := json.loads(host.read_text()).get('others_cpus', 0)) > 1:
        print(f'others used {others} CPUs of {HOST} beside the game: a FAIL for slowness needs a second run')
    return 0 if verdict['passed'] else 1


def write_result(path, a, checks, evidence, broken):
    """release-check.json. A rule nobody could judge is "none"; "pass" needs every rule but those marked "not run"."""
    said = {name: 'none' if name not in checks else word(checks[name]['passed']) for name in RULES}
    result = 'fail' if 'fail' in said.values() else 'none' if 'none' in said.values() or BED_REV == WORKING else 'pass'
    Path(path).write_text(json.dumps({
        'format': 1, 'profile': PROFILE, 'kernel': a.core, 'frontend': a.frontend, 'usbipd': a.usbipd, 'launcher': a.launcher, 'testbed': BED_REV, 'date': time.strftime('%Y-%m-%dT%H:%M:%SZ', time.gmtime()), 'result': result,
        'not_covered': NOT_COVERED, 'checks': said, 'seen': {name: str(c['seen']) for name, c in checks.items()} | ({'broken': broken} if broken else {}), 'evidence': [str(e) for e in evidence],
    }, indent=1) + '\n')
    print(f'\n{"NO RESULT" if result == "none" else result.upper()}: ' + (', '.join(f'{n} {v}' for n, v in said.items() if v != 'pass') or 'every rule') +
          (f'\nTHE CHECK DID NOT WORK: {broken}' if broken else '') + f'\nNot covered: {NOT_COVERED}\n{path}')
    return {'pass': 0, 'fail': 1, 'none': 2}[result]


WORKING = 'working'
BED_REV = os.environ.get('TB_BED', WORKING)     # the commit this copy of the check is


def from_commit(rev):
    """Goes on as the check of that commit: everything it reads of itself is in a copy of its own, which nobody edits."""
    rev = git(ROOT, 'rev-parse', rev + '^{commit}')
    copy = ROOT / f'testbed/artifacts/desktop/bed-{rev[:12]}-{os.getpid()}'
    copy.mkdir(parents=True)
    with subprocess.Popen(['git', '-C', str(ROOT), 'archive', rev, 'testbed', 'scripts', 'fixtures', ':!testbed/artifacts', ':!testbed/archives'], stdout=subprocess.PIPE) as archive:
        run(['tar', '-xf', '-', '-C', str(copy)], stdin=archive.stdout)
    if archive.returncode:
        raise Broken(f'git archive {rev} of {ROOT}')
    if 'TB_BED' not in (copy / 'testbed/desktop/check.py').read_text():
        shutil.rmtree(copy)
        raise Broken(f'the check of {rev[:12]} is too old to run from a copy')
    os.environ.update(TB_REPO=str(ROOT), TB_BED=rev)
    os.execv(sys.executable, [sys.executable, str(copy / 'testbed/desktop/check.py'), *sys.argv[1:]])


def main():
    if BED_REV != WORKING:
        atexit.register(shutil.rmtree, TREE, ignore_errors=True)
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('action', nargs='?', choices=('run', 'judge', 'image', 'proton'), default='run')
    p.add_argument('path', nargs='?', help='judge: the evidence directory')
    for repo, what in (('frontend', 'ps5_wayland'), ('core', 'lkl-freebsd'), ('usbipd', 'inneros-usbipd'), ('launcher', 'InnerOS-Launcher (only written into the result, not tested)')):
        p.add_argument(f'--{repo}', default='HEAD', help=f'commit or tag of {what}')
    p.add_argument('--testbed', default='HEAD', metavar='REV', help="commit or tag of lkl-freebsd this check itself comes from, or 'working': the files as they are, no release result")
    p.add_argument('--only', action='append', choices=(*PARTS, 'session'), help='only this part, can be given more than once: no release result. '
                   'session: windows and desktop, with Steam')
    p.add_argument('--profile', choices=('profiled', 'release'), default='profiled', help='the build profile to check')
    p.add_argument('--result', help='where release-check.json goes (default: beside the evidence)')
    p.add_argument('--display', default='3840x2160')
    p.add_argument('--small', default='1920x1080')
    p.add_argument('--limit', type=int, default=1500, help='seconds after which the run counts as hung')
    p.add_argument('--label', default='')
    p.add_argument('--keep', action='store_true', help='leave the VM running')
    a = p.parse_args()
    global PROFILE
    PROFILE = a.profile
    try:
        if a.action == 'judge':
            return show(judge(a.path), a.path)
        if a.action == 'image':
            make_image()
            return 0
        if a.action == 'proton':
            make_proton()
            return 0
        if BED_REV == WORKING != a.testbed:
            from_commit(a.testbed)
        a.label = a.label or re.sub(r'[^A-Za-z0-9.-]+', '-', a.frontend) + ('' if PROFILE == 'profiled' else f'-{PROFILE}')
        for name, repo in (('frontend', FRONTEND), ('core', ROOT), ('usbipd', USBIPD), ('launcher', LAUNCHER)):
            setattr(a, name, git(repo, 'rev-parse', getattr(a, name) + '^{commit}'))
        only = set(a.only or PARTS)
        only |= {'steam', 'windows', 'desktop'} if 'session' in only else set()
        parts = [part for part in PARTS if part in only]
        checks, evidence, broken = {}, [], ''
        pieces = core, _, frontend, usbipd = prepare(a.core, a.frontend, a.usbipd)
        # nobody else's VM or test beside the game either
        locks = take(('desk', 'build-vm', 'game', 'small') if TIMED & set(parts) else ('desk',), VM_MIB, ROOM_MIB, FILES_MIB, lambda: vm_up(VM_MIB))
        started = time.monotonic()

        def beside():
            with contextlib.suppress(BrokenPipeError):
                print(file=locks.stdin, flush=True)
        try:
            wait_for_cpus()
            load(pieces)
            evidence.append(session(core, frontend, usbipd, a, parts, beside))
            verdict = judge(evidence[0])
            show(verdict, evidence[0])
            checks, broken = verdict['checks'], verdict['broken']
        except (Broken, subprocess.TimeoutExpired) as error:
            broken = str(error)
        finally:
            if not a.keep:
                vm_gone()
            locks.terminate()
        print(f'the run: {(time.monotonic() - started) / 60:.1f} min')
        return write_result(a.result or ROOT / f'testbed/artifacts/desktop/release-check-{a.label}.json', a, checks, evidence, broken)
    except (Broken, subprocess.TimeoutExpired) as error:
        print(f'THE CHECK DID NOT WORK (no verdict): {error}', file=sys.stderr)
        return 2


if __name__ == '__main__':
    sys.exit(main())
