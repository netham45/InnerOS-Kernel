#!/usr/bin/env python3
"""Nested KWin presents Vulkan (docs/PS5_WAYLAND_VENUS_PULSE_PLAN.md 3.10/3.11; the strict row of the KWin 6 distributions).

    B9_DISTRO=fedora43|arch|debian13|ubuntu  core-kwin6.py --slot N --tier 14 --blob BLOB [--output F]

A STOCK guest (no Mesa / Vulkan / GBM / EGL environment variable, no configuration file) runs a nested kwin_wayland on the bridge's Wayland socket; the OUTER compositor is ps5wl, the
console's own compositor (compositor/src/ps5wl.c with the pinned wlroots 0.20.2 and its patch set), built natively on the FreeBSD VM and offering zwp_linux_dmabuf_v1 over host memory.
Rows: KWin composites with OpenGL (zink on Venus), stock vkcube presents 3 x 300 frames through it (strict: no SURFACE_LOST, no degrade), the outer's own screen shows the cube
(wlr-screencopy of the outer), the bridge translated Linux dma-bufs into FreeBSD shared-memory objects (dmabuf_rights_out), no import errors, nothing leaks.
"""
import importlib.util
import json
import os
import re
import shlex
import subprocess
import sys
import tarfile
import io
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parent
DISTRO_NAME = os.environ.get('B9_DISTRO', 'ubuntu')
os.environ.setdefault('SESSION_ROOT_GB', '14')
if DISTRO_NAME != 'ubuntu':
    os.environ['K5_DISTRO'] = DISTRO_NAME
    sys.path.insert(0, str(HERE / 'distro'))
    import guest_image
    os.environ.setdefault('LKL_SSH_USER', guest_image.manifest(DISTRO_NAME)['ssh_user'])
    os.environ.setdefault('SESSION_USER', os.environ['LKL_SSH_USER'])


def load(name, filename):
    spec = importlib.util.spec_from_file_location(name, HERE / filename)
    module = importlib.util.module_from_spec(spec)
    sys.modules[name] = module
    spec.loader.exec_module(module)
    return module


cs = load('core_session_for_kwin6', 'core-session.py')
cb, k5, common, wu = cs.cb, cs.k5, cs.common, cs.wu
PS5WAYLAND = Path(os.environ.get('PS5WAYLAND', Path.home() / 'ps5_wayland'))
OUTER_NAME = 'ps5wl-0'
OUTER_GUEST = '/run/lkl-bridge/ps5wl-0'
PS5WL_FREEBSD = '/opt/ps5wl/bin/ps5wl'
GUEST_SH = ROOT / 'fixtures/kwin6/guest.sh'
CAPTURE_C = ROOT / 'fixtures/wl/wl_capture.c'
WLR_XML = 'wlr-screencopy-unstable-v1.xml'
USER = cs.SESSION_USER
VKCUBE_RUNS = int(os.environ.get('KWIN6_VKCUBE_RUNS', '3'))
VKCUBE_FRAMES = int(os.environ.get('KWIN6_VKCUBE_FRAMES', '300'))

# package sets: Mesa >= 25.1 and the KWin of the distribution, the Vulkan tools, and what builds wl_capture
DISTROS = dict(
    ubuntu=dict(update='sudo -n apt-get -o APT::Update::Error-Mode=any update', install='sudo -n env DEBIAN_FRONTEND=noninteractive apt-get install -y',
                packages='kwin-wayland vulkan-tools mesa-vulkan-drivers libgl1-mesa-dri libgbm1 dbus-user-session dbus-x11 xwayland wayland-utils gcc libwayland-dev wayland-protocols'),
    debian13=dict(update='sudo -n apt-get -o APT::Update::Error-Mode=any update', install='sudo -n env DEBIAN_FRONTEND=noninteractive apt-get install -y',
                  packages='kwin-wayland vulkan-tools mesa-vulkan-drivers libgl1-mesa-dri libgbm1 dbus-user-session dbus-x11 xwayland wayland-utils qt6-wayland gcc libwayland-dev wayland-protocols'),
    fedora43=dict(update='sudo -n dnf -y makecache', install='sudo -n dnf -y install --setopt=install_weak_deps=False',
                  packages='kwin mesa-vulkan-drivers mesa-dri-drivers mesa-libgbm vulkan-tools vulkan-loader xorg-x11-server-Xwayland qt6-qtwayland dbus-daemon dbus-tools wayland-utils gcc wayland-devel wayland-protocols-devel'),
    arch=dict(update='sudo -n pacman -Sy --noconfirm', install='sudo -n pacman -S --noconfirm --needed',
              packages='kwin vulkan-virtio vulkan-tools mesa xorg-xwayland qt6-wayland dbus wayland-utils gcc wayland wayland-protocols'),
)
DISTRO = DISTROS[DISTRO_NAME]
BINARIES = ('kwin_wayland', 'vkcube', 'vulkaninfo', 'dbus-run-session', 'dbus-send', 'gcc', 'wayland-scanner', 'wayland-info')


def mgmt_put(q, step, data, remote, timeout=300):
    """A command in the FreeBSD management session with `data` on its stdin (the staging of sources that are not in this repository)."""
    key = cb.default_key()
    command = ['ssh', '-i', str(key), '-o', 'BatchMode=yes', '-o', 'IdentitiesOnly=yes', '-o', 'StrictHostKeyChecking=no', '-o', 'UserKnownHostsFile=/dev/null',
               '-o', 'ConnectTimeout=15', '-o', f'ProxyCommand=ssh -o BatchMode=yes {shlex.quote(q.args.host)} -W %h:%p', '-p', str(2300 + q.args.slot * 10),
               'root@127.0.0.1', '/bin/sh -c ' + shlex.quote(remote)]
    started = time.monotonic()
    result = subprocess.run(command, input=data, capture_output=True, timeout=timeout)
    q.emit(dict(kind='command', step=step, command=['mgmt-put', remote], exit_status=result.returncode, timed_out=False, stdout=result.stdout.decode(errors='replace')[-2000:],
                stderr=result.stderr.decode(errors='replace')[-1000:], elapsed_seconds=time.monotonic() - started))
    if result.returncode != 0:
        raise common.Failure(step + ': ' + (result.stdout + result.stderr).decode(errors='replace')[-1500:])
    return result.stdout.decode(errors='replace')


def ps5wl_source_tar():
    """wlroots 0.20.2 + patches + ps5wl.c and its modules (key routing, session, quit prompt) + the audio shim + the build script, as one tar stream."""
    wanted = {
        'wlroots-0.20.2.tar.gz': PS5WAYLAND / '.cache/deps/wlroots-0.20.2.tar.gz',
        'ps5wl.c': PS5WAYLAND / 'compositor/src/ps5wl.c',
        'audio/audio.c': PS5WAYLAND / 'compositor/src/audio/audio.c',
        'audio/audio.h': PS5WAYLAND / 'compositor/src/audio/audio.h',
        'keyroute.c': PS5WAYLAND / 'compositor/src/keyroute.c',
        'keyroute.h': PS5WAYLAND / 'compositor/src/keyroute.h',
        'session.c': PS5WAYLAND / 'compositor/src/session.c',
        'session.h': PS5WAYLAND / 'compositor/src/session.h',
        'session_ops.h': PS5WAYLAND / 'compositor/src/session_ops.h',
        'session_cmd.c': PS5WAYLAND / 'compositor/src/session_cmd.c',
        'quitprompt.c': PS5WAYLAND / 'compositor/src/quitprompt.c',
        'quitprompt.h': PS5WAYLAND / 'compositor/src/quitprompt.h',
        'audio_stub.c': ROOT / 'fixtures/ps5wl_freebsd/audio_stub.c',
        'build.sh': ROOT / 'fixtures/ps5wl_freebsd/build.sh',
    }
    for patch in sorted((PS5WAYLAND / 'deps/ps5/patches/wlroots').glob('*.patch')):
        if patch.name.split('-')[0] in ('0003', '0006'):       # the PS5 SDK libc compatibility link (0003) and its FreeBSD-only condition (0006): the VM is a native FreeBSD
            continue
        wanted['patches/' + patch.name] = patch
    buffer = io.BytesIO()
    with tarfile.open(fileobj=buffer, mode='w') as tar:
        for name, path in wanted.items():
            tar.add(str(path), arcname=name)
    return buffer.getvalue()


def verdict(q, name, condition, details=None):
    """An independent row: a failing verdict is recorded and the gate goes on, so one finding never hides the rows after it (the run still ends failed)."""
    return q.gate(name, lambda: q.check(name, condition, details))


def stats_gpu(q, step):
    rows = q.control(step, 'gpu', 'stats')
    return next((r for r in rows if r.get('operation') == 'gpu'), {})


def guest(q, step, command, limit=300, required=True):
    return q.gssh(step, f'OUTER={OUTER_GUEST} sh /tmp/kwin6-guest.sh {command}', limit, required=required)


def kwin6_gate(q):
    q.wait_ssh()
    q.grow_root()
    base_bridge = q.bridge('baseline-bridge', 'stats')
    base_gpu = stats_gpu(q, 'baseline-gpu')
    base_status = q.status('baseline')

    # --- the outer compositor: ps5wl, built natively on the FreeBSD VM, and its bridge endpoint ---
    q.native_server_dir_setup()
    have = q.mgmt('ps5wl-have', f'test -x {PS5WL_FREEBSD} && echo yes || echo no').strip()
    if have != 'yes':
        mgmt_put(q, 'ps5wl-stage', ps5wl_source_tar(), 'rm -rf /tmp/ps5wl-src && mkdir -p /tmp/ps5wl-src && tar -x -C /tmp/ps5wl-src')
        out = q.mgmt('ps5wl-build', 'cd /tmp/ps5wl-src && sh build.sh /tmp/ps5wl-src > /tmp/ps5wl-build.log 2>&1; echo rc=$?; tail -3 /tmp/ps5wl-build.log', 3000)
        q.check('kwin6-ps5wl-built', 'rc=0' in out and 'PS5WL_BUILT' in out, out[-800:])
    q.mgmt('ps5wl-start', f'pkill -x ps5wl; rm -f {cb.SERVER_DIR}/{OUTER_NAME}; cd /opt/ps5wl && (XDG_RUNTIME_DIR={cb.SERVER_DIR} WLR_RENDERER=pixman XKB_CONFIG_ROOT=/usr/local/share/X11/xkb '
                          f'nohup {PS5WL_FREEBSD} -b headless -d {OUTER_NAME} > /tmp/ps5wl.log 2>&1 </dev/null & echo $! > /tmp/ps5wl.pid); sleep 3; test -S {cb.SERVER_DIR}/{OUTER_NAME}')
    add = q.bridge('add-outer', 'add', '--dir', cb.SERVER_DIR, '--name', OUTER_NAME, '--guest', OUTER_GUEST, '--mode', '0666', '--max-conn', '16')
    q.check('kwin6-endpoint-added', add.get('eps_live') == 1, add)
    time.sleep(2.0)

    # --- the guest's packages (stock) and the two fixtures ---
    q.gssh('pkg-update', DISTRO['update'], 900)
    q.gssh('pkg-install', f'{DISTRO["install"]} {DISTRO["packages"]}', 3600)
    have = q.gssh('kwin6-binaries', f'for b in {" ".join(BINARIES)}; do command -v $b >/dev/null && echo "have $b" || echo "MISSING $b"; done', 60, required=False)
    q.check('kwin6-packages', all(f'have {b}' in have for b in BINARIES), have)
    q.gscp_text('kwin6-guest-script', GUEST_SH.read_text(), '/tmp/kwin6-guest.sh')
    q.gscp_text('kwin6-capture-src', CAPTURE_C.read_text(), '/tmp/wlc-src.c')
    xml = tarfile.open(PS5WAYLAND / '.cache/deps/wlroots-0.20.2.tar.gz').extractfile('wlroots-0.20.2/protocol/' + WLR_XML).read().decode()
    q.gscp_text('kwin6-capture-xml', xml, '/tmp/' + WLR_XML)
    out = q.gssh('kwin6-capture-build', f'mkdir -p /tmp/wlc && cd /tmp/wlc && cp /tmp/wlc-src.c wl_capture.c && cp /tmp/{WLR_XML} . && wayland-scanner client-header {WLR_XML} wlr-screencopy-unstable-v1-client-protocol.h '
                 f'&& wayland-scanner private-code {WLR_XML} wlr-screencopy-unstable-v1-protocol.c && gcc -O2 -Wall wl_capture.c wlr-screencopy-unstable-v1-protocol.c -o wl_capture -lwayland-client && echo built', 300)
    q.check('kwin6-capture-built', 'built' in out, out[-400:])
    q.gssh('render-group', f'sudo -n usermod -aG render,video {USER}', 60, required=False)

    # --- the outer offers linux-dmabuf with the guest's render node as main device (read through the bridge) ---
    out = q.gssh('kwin6-outer-globals', f'WAYLAND_DISPLAY={OUTER_GUEST} XDG_RUNTIME_DIR=/tmp/kw6rt wayland-info 2>&1 | sed -n "/zwp_linux_dmabuf_v1/,/formats/p" | head -8; '
                 f'ls -l /dev/dri/ | head', 90, required=False)
    q.check('kwin6-outer-dmabuf', 'zwp_linux_dmabuf_v1' in out and '0xE280' in out, out[-600:])

    # --- nested KWin on the outer; stock environment ---
    before = q.bridge('kwin6-bridge-before', 'stats')
    out = guest(q, 'kwin6-up', 'up', 240, required=False)
    if 'nested-up' not in out:
        q.gssh('kwin6-diag-log', 'tail -40 /tmp/kwin6.log', 60, required=False)
    verdict(q, 'kwin6-nested-up', 'nested-up' in out, out[-500:])
    if os.environ.get('KWIN6_HOLD_FILE'):       # interactive aid, off by default: wait (guest and outer up, nested KWin running) until the file appears
        end = time.monotonic() + 60 * int(os.environ.get('KWIN6_HOLD_MIN', '120'))
        while time.monotonic() < end and not os.path.exists(os.environ['KWIN6_HOLD_FILE']):
            time.sleep(10)
    q.gssh('kwin6-diag-log', 'tail -30 /tmp/kwin6.log; echo ---; ls -la /tmp/kw6rt', 60, required=False)
    info = guest(q, 'kwin6-info', 'info', 90, required=False)
    gl = re.search(r'Compositing Type:\s*(\S+)', info)
    renderer = re.search(r'OpenGL renderer string:\s*(.+)', info)
    q.emit(dict(kind='diagnostic', step='kwin6-support-information', output=info[-1500:]))
    verdict(q, 'kwin6-compositing-opengl', bool(gl and gl.group(1) == 'OpenGL'), info[-1200:])
    verdict(q, 'kwin6-renderer-zink-venus', bool(renderer and 'zink' in renderer.group(1) and 'Venus' in renderer.group(1)), info[-1200:])

    # --- stock vkcube through it, strict ---
    results = []
    for i in range(VKCUBE_RUNS):
        out = guest(q, f'kwin6-vkcube-{i}', f'vkcube {VKCUBE_FRAMES}', 240, required=False)
        results.append(out)
    verdict(q, 'kwin6-vkcube-strict', all('vkcube rc=0' in r and 'Assertion' not in r and 'SURFACE_LOST' not in r for r in results) and all('IntegratedGpu' in r for r in results), results)

    # --- the outer's own screen shows the cube while it runs, and is empty again afterwards ---
    guest(q, 'kwin6-vkcube-bg', 'vkcube-bg', 60, required=False)
    shown = guest(q, 'kwin6-capture-cube', 'capture /tmp/outer-cube.ppm', 120, required=False)
    guest(q, 'kwin6-vkcube-stop', 'down', 60, required=False)
    guest(q, 'kwin6-up-again', 'up', 240, required=False)
    gone = guest(q, 'kwin6-capture-empty', 'capture /tmp/outer-empty.ppm', 120, required=False)
    m1 = re.search(r'distinct\(first 8\) (\d+)', shown)
    m2 = re.search(r'distinct\(first 8\) (\d+)', gone)
    verdict(q, 'kwin6-outer-shows-cube', bool(m1 and int(m1.group(1)) >= 5), shown)
    verdict(q, 'kwin6-outer-empty-without-it', bool(m2 and int(m2.group(1)) == 1), gone)

    # --- the bridge and the GPU did what S1/S2 promise, and nothing is left ---
    guest(q, 'kwin6-down', 'down', 60, required=False)
    time.sleep(3.0)
    after = q.bridge('kwin6-bridge-after', 'stats')
    gpu = stats_gpu(q, 'kwin6-gpu-after')
    verdict(q, 'kwin6-dmabuf-translated', after.get('dmabuf_rights_out', 0) - before.get('dmabuf_rights_out', 0) >= VKCUBE_RUNS and after.get('rights_rejected') == before.get('rights_rejected'),
            dict(before=before, after=after))
    verdict(q, 'kwin6-gpu-imports', gpu.get('imports', 0) - base_gpu.get('imports', 0) >= VKCUBE_RUNS and gpu.get('import_errors', 0) == base_gpu.get('import_errors', 0) and gpu.get('ctx_lost', 0) == base_gpu.get('ctx_lost', 0), dict(base=base_gpu, after=gpu))
    verdict(q, 'kwin6-no-leak', after.get('conns_live') == 0 and after.get('window_slots') == 0 and gpu.get('ctx_live') == 0 and gpu.get('blobs_live') == 0 and gpu.get('imports_live') == 0, dict(bridge=after, gpu=gpu))


def main():
    gate_args = sys.argv[1:]
    slot = k5.slot_of(gate_args)

    def default(flag, value):
        if flag not in gate_args and not any(item.startswith(flag + '=') for item in gate_args):
            sys.argv.extend([flag, str(value)])
    default('--output', cb.ROOT / f'artifacts/core-kwin6-{DISTRO_NAME}.jsonl')
    default('--ram-mib', 2048)
    default('--cmdline', k5.KERNEL_CMDLINE)
    q = cs.SessionGate('bridge')
    q.planned = ['session-root-grown', 'kwin6-endpoint-added', 'kwin6-packages', 'kwin6-capture-built', 'kwin6-outer-dmabuf', 'kwin6-nested-up', 'kwin6-compositing-opengl', 'kwin6-renderer-zink-venus',
                 'kwin6-vkcube-strict', 'kwin6-outer-shows-cube', 'kwin6-outer-empty-without-it', 'kwin6-dmabuf-translated', 'kwin6-gpu-imports', 'kwin6-no-leak']
    q.up_args = k5.up_args_for(slot)
    q.extra = dict(ssh_port=k5.ssh_port_for(slot), ready_timeout=int(os.environ.get('K5_READY_TIMEOUT', 900)))
    return q.execute(kwin6_gate)


if __name__ == '__main__':
    sys.exit(main())
