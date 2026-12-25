#!/usr/bin/env python3
"""The desktop release check: the user's Bazzite desktop on the whole stack, on kvmhost. One command, one result, about 15 minutes.

    testbed/desktop/check.py --frontend v0.1.67-pf353 --core v0.1.72-pf209
    testbed/desktop/check.py --frontend REV --core REV --keep        # leaves the VM up afterwards
    testbed/desktop/check.py image                                   # once: installs Bazzite on kvmhost, about 35 minutes
    testbed/desktop/check.py judge testbed/artifacts/desktop/RUN      # judges saved evidence again

REV is a commit or tag of ~/ps5_wayland and ~/lkl-freebsd (default: HEAD of both). What runs, all of it the real thing unless said:
Bazzite with KWin, Plasma and Steam, installed by the InnerOS installer -> the guest's Mesa -> our guest kernel (SMP) -> our core ->
gpud with our virglrenderer patches -> Zink with our Mesa patches -> a Vulkan layer with RADV's own code for freed buffers -> lavapipe.
gpud runs inside our compositor, built as for the PS5, and the screenshots are what that compositor puts out, the pointer included.

Stand-ins: bed/sony.c for Sony's libraries (video output, direct memory), bed/session.c for the core's loader and BOOT, layer/ for RADV's
memory rules (freed buffers, image sizes). So this can't see: RADV itself (its compiler, formats, tiling, lost GPU, long waits), the arena
its memory comes from, screen buffers shown directly or in one physical piece, Sony's kernel, scheduler and memory limits, sound,
controllers and USB, sleep, a guest with more than 3.5 GiB, and real speed: the picture is drawn by the CPU, so slowness is no failure.

The first run of a version builds it (on kvmhost and in the VM); later runs reuse it. Evidence: testbed/artifacts/desktop/RUN/.
Exit status 0: PASS, 1: FAIL, 2: the check itself didn't work."""
import argparse
import hashlib
import importlib.util
import json
import os
import re
import shlex
import subprocess
import sys
import threading
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parent.parent
FRONTEND = Path(os.environ.get('TB_FRONTEND') or Path.home() / 'ps5_wayland')
sys.path[:0] = [str(ROOT / 'scripts/kvm-kmod')]
from vm_key import resolve_ssh_key  # noqa: E402

HOST = 'kvmhost'
STORE = '/root/dgate'                       # on kvmhost: the installed Bazzite disk, the FreeBSD base, built pieces
TB = '/home/builder/tb'                     # in the VM
SLOT = 2
PORT = 2300 + SLOT * 10
VM_MIB, BUILD_VM_MIB, VM_CPUS = 6144, 4096, 6
GUEST_MIB, HOST_MIB = 3584, 736             # the guest's memory, GPU memory included; the host's own GPU memory, as on the console
OTHER_LIMIT = 'systemd-run --scope -q -p MemoryMax=2G'
SSH_OPTS = ['-o', 'BatchMode=yes', '-o', 'IdentitiesOnly=yes', '-o', 'StrictHostKeyChecking=no', '-o', 'UserKnownHostsFile=/dev/null',
            '-o', 'LogLevel=ERROR', '-o', 'ConnectTimeout=20', '-o', 'ServerAliveInterval=15', '-o', 'ServerAliveCountMax=8']
VM_SSH = ['ssh', '-i', str(resolve_ssh_key(ROOT)), *SSH_OPTS, '-o', f'ProxyCommand=ssh -o BatchMode=yes {HOST} -W %h:%p', '-p', str(PORT)]
HOST_TO_VM = shlex.join(['ssh', '-i', '/root/klkl/id_ed25519', *SSH_OPTS, '-p', str(PORT)])
# The console build's own trace options: the GPU lines the verdict reads exist only with them.
CORE_OPTIONS = '-DLKL_TARGET_GPU_CTX_TRACE=1 -DLKL_GPU_RES_TRACE=1 -DLKL_GPU_BLOB_TRACE=1'
# The console's GPU device, which the core leaves off for FreeBSD (core/include/lkl_target.h): the compositor shows the guest's own screen
# buffers and its pointer, textures use guest pages in place, submits are joined and answered later, the cursor has its own lane, EDID.
CONSOLE_GPU = (' -DLKL_GPU_ZC_PRESENT=1 -DLKL_TARGET_GUEST_POINTER=1 -DLKL_GPU_STAGING=0 -DLKL_GPU_ASYNC_STATUS=1 -DLKL_GPU_COALESCE=8 '
               '-DLKL_GPU_SETTLE_TARGETED=1 -DLKL_GPU_CURSOR_LANE=1 -DLKL_GPU_EDID=1')


class Broken(Exception):
    """The check itself failed: no verdict about the build."""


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
    r = run([sys.executable, str(ROOT / 'scripts/kvm-kmod.py'), argv[0], '--slot', str(SLOT), *argv[1:]], timeout=timeout, check=False)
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
    r = kvm(f'cd {src} && {OTHER_LIMIT} make core-blob PRIVATE=dgate LKL_CORE_TEST=1 CORE_SMP=1 CORE_JOBS=8 '
            f'CORE_LKL_SOURCE=/root/testbed/src/lkl.git > {STORE}/{name}.log 2>&1; echo EXIT=$?; tail -20 {STORE}/{name}.log', timeout=3000)
    if 'EXIT=0' not in r.stdout:
        raise Broken(f'the core did not build:\n{r.stdout[-3000:]}')


def have(name):
    return kvm(f'test -f {STORE}/pieces/{name}.tar', check=False).returncode == 0


def piece(kind, name, *argv):
    """Builds one piece in the VM and keeps it on kvmhost."""
    r = vm(f'sh {TB}/testbed/desktop/vm/pieces.sh {kind} {name} {" ".join(argv)} > {TB}/{name}.log 2>&1; echo EXIT=$?; tail -30 {TB}/{name}.log', timeout=7200)
    if 'EXIT=0' not in r.stdout:
        raise Broken(f'{kind} did not build:\n{r.stdout[-4000:]}')
    kvm(f'mkdir -p {STORE}/pieces && {HOST_TO_VM} root@127.0.0.1 tar -C {TB} -cf - {name} > {STORE}/pieces/{name}.tar.new && '
        f'mv {STORE}/pieces/{name}.tar.new {STORE}/pieces/{name}.tar', timeout=1200)


def prepare(core_rev, frontend_rev):
    options = CORE_OPTIONS + CONSOLE_GPU
    if kvm(f'test -f {STORE}/image/deployment.json', check=False).returncode:
        raise Broken('there is no Bazzite disk on kvmhost yet: run `testbed/desktop/check.py image` once')
    core, frontend = f'core-{core_rev[:12]}-{digest(options, CORE_EDIT)}', f'frontend-{frontend_rev[:12]}-{bed_id()}'
    mesa = 'mesa-' + digest(*(git(FRONTEND, 'rev-parse', f'{frontend_rev}:{p}') for p in ('deps/mesa/patches', 'deps/versions.lock.json')),
                            (HERE.parent / 'vm/mesa.sh').read_text(), (HERE / 'vm/pieces.sh').read_text(), (HERE / 'layer/radv_retire.py').read_text())
    missing = [n for n in (core, mesa, frontend) if not have(n)]
    if core in missing:
        log(f'building the core {core_rev[:12]}')
        core_blob(core_rev, core, options)
    if missing:
        vm_up(BUILD_VM_MIB)
        load([n for n in (core, mesa, frontend) if n not in missing])
        build(core, mesa, frontend, frontend_rev, missing)
    vm_up(VM_MIB)
    load((core, mesa, frontend))
    return core, frontend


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
    for kind, name, argv in (('mesa', mesa, ()), ('frontend', frontend, (mesa, core))):
        if name in missing:
            log(f'building {kind} {name} in the VM')
            stage_sources(FRONTEND, frontend_rev, f'{STORE}/src/{name}', ('gpu-server', 'deps', 'common', 'env', 'compositor'))
            # the pinned archives this machine already has; deps/sources.py checks their hashes and fetches the rest
            archives = [p for p in (FRONTEND / '.cache/deps').glob('*') if p.name.startswith(('mesa-', 'pacbrew-mesa-', 'virglrenderer-', 'wlroots-'))]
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


def bed_id():
    """The test bed's own code that is compiled into the frontend's pieces."""
    return digest(*(p.read_text() for d in ('layer', 'bed') for p in sorted((HERE / d).rglob('*')) if p.is_file()), (HERE / 'vm/compositor.py').read_text(),
                  (HERE / 'vm/pieces.sh').read_text())


def vm_up(mib):
    base = f'{STORE}/freebsd.qcow2'
    if kvm(f'test -f {base}', check=False).returncode:
        log('making the FreeBSD base with its packages (once)')
        harness('reset', timeout=300)
        harness('up', '--tier', '14', '--mem-mib', '4096', '--smp', str(VM_CPUS), '--timeout', '300')
        vm('env ASSUME_ALWAYS_YES=yes pkg install -y ca_root_nss meson ninja pkgconf python3 py312-pyyaml vulkan-headers vulkan-loader libdrm '
           'libepoxy libepoll-shim mesa-libs mesa-dri git gmake llvm19 py312-mako py312-packaging glslang bison libelf libX11 libxcb libXext '
           'libXfixes libXxf86vm libxshmfence libXrandr libXdamage xorgproto wayland wayland-protocols libxkbcommon pixman xkeyboard-config '
           'evdev-proto && '
           'pkg clean -ay && sync', timeout=3000)
        vm('shutdown -p now', check=False)          # the harness's `down` pulls the plug
        kvm(f'for i in $(seq 60); do kill -0 $(cat /root/klkl/slot{SLOT}/qemu.pid) 2>/dev/null || exit 0; sleep 1; done; exit 1')
        harness('down', timeout=300)
        kvm(f'cp --sparse=always /root/klkl/slot{SLOT}/disk.qcow2 {base} && chmod 444 {base}', timeout=600)
    harness('reset', timeout=300)
    log(f'starting the VM: slot {SLOT}, {mib} MiB, {VM_CPUS} CPUs')
    for attempt in range(60):
        try:
            return harness('up', '--tier', '14', '--mem-mib', str(mib), '--smp', str(VM_CPUS), '--timeout', '300', '--base-image', base,
                           '--data-disk', f'{STORE}/image/bazzite.raw')
        except Broken as error:
            if 'insufficient free memory' not in str(error) or attempt == 59:
                raise
            if not attempt:
                log(f'waiting for memory on {HOST}: {error}')
            time.sleep(30)


def idle_cpus():
    """How many of kvmhost's CPUs did nothing during three seconds."""
    a, b = ([int(n) for n in line.split()[1:9]] for line in kvm("grep '^cpu ' /proc/stat; sleep 3; grep '^cpu ' /proc/stat").stdout.splitlines())
    spent = [y - x for x, y in zip(a, b)]
    return (spent[3] + spent[4]) / sum(spent) * int(kvm('nproc').stdout)


def wait_for_cpus():
    """A session that shares its CPUs is slow enough to look broken: it starts when they are free."""
    for attempt in range(20):
        idle = idle_cpus()
        if idle >= VM_CPUS:
            return
        if not attempt:
            log(f'waiting for {VM_CPUS} idle CPUs on {HOST}, {idle:.1f} now')
        time.sleep(30)
    raise Broken(f'{HOST} is too busy for a verdict: {idle:.1f} idle CPUs, a session needs {VM_CPUS}')


def bazzite_boot(deployment):
    """The ostree argument and early mounts of the installed deployment, as the console's launcher makes them (scripts/core-bazzite.py)."""
    spec = importlib.util.spec_from_file_location('core_bazzite', ROOT / 'scripts/core-bazzite.py')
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
def session(core, frontend, a):
    ostree, mounts = bazzite_boot(json.loads(kvm(f'cat {STORE}/image/deployment.json').stdout))
    config = {'core': core, 'frontend': frontend, 'guest_mib': GUEST_MIB, 'host_mib': HOST_MIB, 'guest_cpus': VM_CPUS, 'swap_mib': 4096,
              'display': a.display, 'small': a.small, 'rounds': a.rounds, 'settle_s': 12, 'mounts': mounts,
              'cmdline': f'loglevel=7 printk.devkmsg=on console=ttyLKL0 {ostree} zswap.enabled=0'}
    out = ROOT / 'testbed/artifacts/desktop' / f'{time.strftime("%Y%m%dT%H%M%S")}-{a.label}'
    out.mkdir(parents=True)
    (out / 'config.json').write_text(json.dumps({**config, 'frontend_rev': a.frontend, 'core_rev': a.core}, indent=1))
    remote = f'{TB}/runs/session'
    vm(f'rm -rf {remote} && mkdir -p {remote} && cat > {remote}/config.json', input=json.dumps(config))
    kvm(f'{HOST_TO_VM} root@127.0.0.1 "umask 077; cat > /root/guest_key" < {STORE}/image/guest_key')
    log('session: boot, drive, halt')
    with subprocess.Popen([*VM_SSH, 'root@127.0.0.1', f'python3 {TB}/testbed/desktop/vm/drive.py {remote}/config.json {remote}'],
                          stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True) as proc:
        # SIGINT: it saves the evidence and halts the guest
        overrun = threading.Timer(a.limit, vm, ('pkill -INT -f vm/drive.py',), {'check': False})
        overrun.start()
        with open(out / 'drive.log', 'w') as log_file:
            for line in proc.stdout:
                log_file.write(line)
                if line.startswith('{'):
                    row = json.loads(line)
                    log(f"  {row['n']:3} {row['step']}: " + ('NO CHANGE' if row.get('stopped') else f"{row.get('changed_s', '-')} s") +
                        f", lit {row.get('lit')}")
                elif line.startswith(('DEAD', 'Traceback')):
                    log(' ', line.strip())
        overrun.cancel()
    pressure = re.search(r'some .*avg300=([\d.]+)', kvm('cat /proc/pressure/cpu').stdout)[1]
    (out / 'host.json').write_text(json.dumps({'cpu_pressure_300s': float(pressure)}))
    run(['rsync', '-a', '--exclude=*.img', '--exclude=*.core', '-e', shlex.join(VM_SSH), f'root@127.0.0.1:{remote}/', f'{out}/'], timeout=600)
    return out


# ---- the verdict: only from what the product and the desktop already print ---------------------------------------------------
def jsonl(path):
    return [json.loads(line) for line in path.read_text().splitlines() if line.startswith('{')] if path.exists() else []


def judge(out):
    out = Path(out)
    text = lambda name: (out / name).read_text(errors='replace') if (out / name).exists() else ''
    outcome, steps, stats = json.loads(text('outcome.json') or '{}'), jsonl(out / 'steps.jsonl'), jsonl(out / 'stats.jsonl')
    ring, gpud, journal = text('core-ring.log'), text('gpud.log'), text('guest-journal.txt')
    if not steps:
        raise Broken(f'the desktop never came up: {outcome.get("dead", "no outcome")}; see {out}')
    if not outcome:
        outcome = {'dead': 'it was cut off'}
    checks = {}

    def check(name, bad, seen):
        checks[name] = {'passed': not bad, 'seen': seen}

    gpu = [r for r in stats if r['gpu']]
    refused = {m[0]: 0 for m in re.findall(r'gpu err window ms=\d+ cmd=(0x[0-9a-f]+) count=(\d+)', ring)}
    for cmd, count in re.findall(r'gpu err window ms=\d+ cmd=(0x[0-9a-f]+) count=(\d+)', ring):
        refused[cmd] += int(count)
    creates = {c: n for c, n in refused.items() if c in ('0x101', '0x10c', '0x204', '0xf02', '0xf03')}
    check('no GPU buffer refused', creates, f'refused creates {creates or 0}; other failed commands { {c: n for c, n in refused.items() if c not in creates} or 0}')
    fb = re.findall(r'Invalid framebuffer status[^\n]*|Framebuffer incomplete[^\n]*|GL_FRAMEBUFFER_UNSUPPORTED|GL_OUT_OF_MEMORY[^\n]*', journal)
    check('no broken framebuffer', fb, f'{len(fb)} lines' + (f', first: {fb[0][:120]}' if fb else ''))

    # cursor commands are answered without the response counters (do_cursor in core/dev/dev_gpu_scanout.c)
    behind = lambda g: g['requests'] - g['resp_ok'] - g['resp_err'] - g['cursor_requests']
    longest = start = 0
    for before, after in zip(gpu, gpu[1:]):
        # the queue holds requests and none came back between two samples
        if behind(after['gpu']) > 0 and behind(before['gpu']) > 0 and after['gpu']['resp_ok'] == before['gpu']['resp_ok']:
            start = start or before['t']
            longest = max(longest, after['t'] - start)
        else:
            start = 0
    check('the GPU command queue keeps moving', longest >= 10, f'longest standstill with requests waiting {longest:.0f} s, most requests waiting '
                                                               f'{max((behind(r["gpu"]) for r in gpu), default=None)}')
    waits = [int(m) for m in re.findall(r'gpu retire proof still waiting kind=\d+ res=\d+ waited_ms=(\d+)', ring)]
    check('freed textures come back', waits and max(waits) >= 5000, f'{len(waits)} waits over the limit, longest {max(waits, default=0)} ms')
    end = outcome.get('gpu_end')
    check('nothing waits at the end', end is None or behind(end) > 0, f'{behind(end) if end else "no answer"} requests unanswered')

    stopped = [f"{s['n']} {s['step']}" for s in steps if s.get('stopped')]
    check('the picture follows every step', stopped or outcome.get('dead'), f'{len(stopped)} of {len(steps)} steps without a change: {stopped[:6]}'
          + (f"; the session died: {outcome['dead']}" if outcome.get('dead') else ''))
    hidden = [f"{s['n']} {s['step']}" for s in steps if s['step'].startswith('cursor') and s.get('result') != 'cursor shown']
    check('the cursor is on the picture', hidden, f'missing in {len(hidden)} of {sum(s["step"].startswith("cursor") for s in steps)} looks: {hidden[:6]}')
    failed = [f"{s['n']} {s['step']}: {s['result']}" for s in steps if s.get('result', '').startswith(('NOT STARTED', 'no mode'))]
    check('every program and resolution starts', failed, f'{len(failed)} did not: {failed[:4]}')
    black = [f"{s['n']} {s['step']}" for s in steps if s.get('lit', 1) < 0.05]
    check('no black screen', black, f'{len(black)} steps ended black: {black[:6]}')
    dumps = [line for line in text('guest-coredumps.txt').splitlines() if re.search(r'SIG[A-Z]+', line)]
    crashes = re.findall(r'GPU process exited unexpectedly[^\n]*|context lost via Skia OOM|Renderer process crashed[^\n]*', journal)
    restarted = {name for a, b in zip(steps, steps[1:]) for name in a['pids'] if b['pids'] and b['pids'].get(name) != a['pids'][name]
                 and name != 'Xwayland'}
    check('no program crashed', dumps or crashes or restarted, f'{len(dumps)} core dumps, {len(crashes)} browser GPU failures, restarted: {sorted(restarted) or "none"}'
          + (f'; first: {(dumps + crashes)[0][:140]}' if dumps or crashes else ''))
    before, after = outcome.get('memory_before') or {}, outcome.get('memory_after') or {}
    lost = (before['MemAvailable'] - after['MemAvailable']) >> 10 if before and after else None
    check('memory comes back', lost is None or lost > 400, f'{lost} MiB less available than before the first program')
    halted = outcome.get('halt') or {}
    check('clean halt', not halted or halted.get('poweroff_s') is None or any(halted.get(k) != 0 for k in ('halt', 'reset', 'unload')), json.dumps(halted))
    alive, left = outcome.get('alive', {}), outcome.get('compositor_exit')
    check('the compositor stays up and ends cleanly', not alive.get('compositor') or left != 0,
          f'running after the guest\'s end: {alive.get("compositor")}, exit status {left}')
    check('the kernel stays quiet', (bad := re.findall(r'BUG: [^\n]*|Oops[^\n]*|blocked for more than (?:[3-9]\d|\d{3,}) seconds[^\n]*|Kernel panic[^\n]*|core DEAD[^\n]*', ring)),
          f'{len(bad)} lines' + (f', first: {bad[0][:140]}' if bad else ''))
    verdict = {'passed': all(c['passed'] for c in checks.values()), 'steps': len(steps), 'seconds': outcome.get('seconds'), 'checks': checks}
    (out / 'verdict.json').write_text(json.dumps(verdict, indent=1))
    return verdict


def show(verdict, out):
    for name, c in verdict['checks'].items():
        print(f"{'ok  ' if c['passed'] else 'FAIL'} {name}: {c['seen']}")
    print(f"\n{'PASS' if verdict['passed'] else 'FAIL'}: {verdict['steps']} steps in {verdict['seconds']} s; evidence in {out}")
    host = Path(out) / 'host.json'
    if host.exists() and (pressure := json.loads(host.read_text())['cpu_pressure_300s']) > 15:
        print(f'{HOST} was overloaded at the end (programs waited for a CPU {pressure:.0f} % of the time): a FAIL for slowness needs a second run')
    return 0 if verdict['passed'] else 1


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('action', nargs='?', choices=('run', 'judge', 'image'), default='run')
    p.add_argument('path', nargs='?', help='judge: the evidence directory; image: makes the Bazzite disk, once')
    p.add_argument('--frontend', default='HEAD', help='commit or tag of ps5_wayland')
    p.add_argument('--core', default='HEAD', help='commit or tag of lkl-freebsd')
    p.add_argument('--rounds', type=int, default=3)
    p.add_argument('--display', default='3840x2160')
    p.add_argument('--small', default='1920x1080')
    p.add_argument('--limit', type=int, default=1500, help='seconds after which the session counts as hung')
    p.add_argument('--label', default='')
    p.add_argument('--keep', action='store_true', help='leave the VM running')
    a = p.parse_args()
    try:
        if a.action == 'judge':
            return show(judge(a.path), a.path)
        if a.action == 'image':
            make_image()
            return 0
        a.label = a.label or re.sub(r'[^A-Za-z0-9.-]+', '-', a.frontend)
        a.frontend, a.core = git(FRONTEND, 'rev-parse', a.frontend + '^{commit}'), git(ROOT, 'rev-parse', a.core + '^{commit}')
        started = time.monotonic()
        core, frontend = prepare(a.core, a.frontend)
        wait_for_cpus()
        try:
            out = session(core, frontend, a)
        finally:
            if not a.keep:
                harness('reset', timeout=300)
        code = show(judge(out), out)
        print(f'whole run: {(time.monotonic() - started) / 60:.1f} min')
        return code
    except (Broken, subprocess.TimeoutExpired) as error:
        print(f'THE CHECK DID NOT WORK (no verdict): {error}', file=sys.stderr)
        return 2


if __name__ == '__main__':
    sys.exit(main())
