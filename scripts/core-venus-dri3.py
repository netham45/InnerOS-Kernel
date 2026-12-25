#!/usr/bin/env python3
"""Run the Venus DRI3 fixture on the canonical Ubuntu guest and matched native gpud.

Build the blob with CORE_CFLAGS_EXTRA='-DLKL_GPU_STAGING=1 -DLKL_GPU_ZC_PRESENT=0': the host gpud maps no guest pages and has no presenter, so the console's
values (core/include/lkl_target.h) refuse virgl here.

Use an owned, resettable FreeBSD 14 slot. --blob is the sealed kernel/core
under test; --frontend-ref identifies the exact ps5_wayland commit. The
runner installs the native GPU build prerequisites into the disposable
overlay and uses the harness's authenticated cloud-init seed unless
--seed-local is given. It does not replace or configure guest Mesa.
"""
import argparse
import importlib.util
import re
import shlex
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
spec = importlib.util.spec_from_file_location('core_interactive_for_dri3', HERE / 'core-interactive.py')
ci = importlib.util.module_from_spec(spec)
spec.loader.exec_module(ci)

SERVER = '/var/run/lkl-dri3'
STAGE = '/var/tmp/lkl-venus-dri3'
PEER = STAGE + '/build/gpud/host/gpud-host'
SOURCE = 'gpu-server/tests/venus-dri3-xcb.c'
ICD = '/usr/local/share/vulkan/icd.d/lvp_icd.x86_64.json'
NATIVE_PACKAGES = (
    'ca_root_nss', 'meson', 'ninja', 'pkgconf', 'python3', 'py312-pyyaml',
    'vulkan-headers', 'vulkan-loader', 'libdrm', 'libepoxy', 'libepoll-shim',
    'mesa-libs', 'mesa-dri',
)

NATIVE_SETUP = f'''set -eu
env ASSUME_ALWAYS_YES=yes pkg install -y {' '.join(NATIVE_PACKAGES)}
python3 -c 'import sys, yaml; assert sys.version_info >= (3, 12), sys.version'
if [ ! -r {ICD} ]; then
    echo "Native lavapipe ICD missing after package installation: {ICD}" >&2
    exit 1
fi
pkg which {ICD}
'''

NATIVE_VIRGL_PROBE = r'''
import socket
import struct
import sys

with socket.socket(socket.AF_UNIX) as sock:
    sock.settimeout(30)
    sock.connect(sys.argv[1])
    with sock.makefile('rwb') as wire:
        name = b'dri3-host-preflight\0'
        wire.write(struct.pack('=II', len(name), 8) + name)  # CREATE_RENDERER: bytes

        def request(op, *words):
            wire.write(struct.pack(f'={len(words) + 2}I', len(words), op, *words))
            wire.flush()
            header = wire.read(8)
            if len(header) != 8:
                raise RuntimeError(f'gpud closed during vtest opcode {op}')
            count, reply = struct.unpack('=II', header)
            if reply != op or count > 16385:
                raise RuntimeError(f'bad vtest header for opcode {op}: {reply}, {count}')
            body = wire.read(4 * count)
            return struct.unpack(f'={count}I', body)

        if request(11, 4) != (4,):  # PROTOCOL_VERSION
            raise RuntimeError('gpud does not negotiate protocol 4')
        previous = 300
        for capset in (1, 2):       # GET_CAPSET (init and cache the actual EGL capabilities)
            reply = request(16, capset, 0)
            size = (len(reply) - 1) * 4
            if not reply or reply[0] != 1 or size < previous:
                raise RuntimeError(f'gpud refused VirGL capset {capset}: {reply[:1]}, {size} bytes')
            previous = size
            print(f'gpud preflight: VirGL capset {capset} = {size} bytes')
        if request(15, 0x10A5) != (1, 3):  # GET_PARAM: retirement proof required by the core.
            raise RuntimeError('gpud refused VirGL retirement proof')
'''

GUEST = r'''set -eu
sudo -n apt-get -o APT::Update::Error-Mode=any update
sudo -n env DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends \
  gcc libc6-dev pkg-config libdrm-dev libvulkan-dev libxcb-dri3-dev libxcb-present-dev \
  mesa-vulkan-drivers vulkan-tools mesa-utils xwayland weston xauth x11-utils strace
sudo -n usermod -aG render,video "$(id -un)"
'''

RUN = r'''set -eu
cd "$1"
cc -O2 -Wall -Wextra -Werror venus-dri3-xcb.c -o venus-dri3-xcb -pthread -ldl \
  -Wl,--export-dynamic $(pkg-config --cflags --libs libdrm vulkan xcb xcb-dri3 xcb-present)
if [ "${LKL_DRI3_PLAIN_ONLY:-0}" = 1 ]; then
    VK_LOADER_DRIVERS_SELECT='*virtio*' timeout 45s ./venus-dri3-xcb --plain-memory-only
    exit
fi
export XDG_RUNTIME_DIR="$PWD/run"
mkdir -m 700 "$XDG_RUNTIME_DIR"
if weston --help 2>&1 | grep -q -- --renderer; then
    backend='--backend=headless --renderer=gl'
else
    backend='--backend=headless-backend.so --use-gl'
fi
rootful=${LKL_DRI3_ROOTFUL:-0}
if [ "$rootful" = 1 ]; then xwayland_option=; else xwayland_option=--xwayland; fi
weston $backend --socket=dri3-fixture --width=1920 --height=1080 $xwayland_option \
  --no-config --idle-time=0 --log="$PWD/weston.log" &
weston=$!
xserver=
trap 'if [ -n "$xserver" ]; then kill "$xserver" 2>/dev/null || :; cat xwayland.log; fi; kill "$weston" 2>/dev/null || :; cat weston.log' EXIT
if [ "$rootful" = 1 ]; then
    export WAYLAND_DISPLAY=dri3-fixture
    for n in $(seq 1 30); do
        [ ! -S "$XDG_RUNTIME_DIR/$WAYLAND_DISPLAY" ] || break
        kill -0 "$weston"
        sleep 1
    done
    test -S "$XDG_RUNTIME_DIR/$WAYLAND_DISPLAY"
    Xwayland :97 -geometry 1920x1080 -fullscreen -nolisten tcp >xwayland.log 2>&1 &
    xserver=$!
    DISPLAY=:97
    for n in $(seq 1 30); do
        if xdpyinfo -display "$DISPLAY" >/dev/null 2>&1; then break; fi
        kill -0 "$xserver"
        sleep 1
    done
    xdpyinfo -display "$DISPLAY" >/dev/null
    unset WAYLAND_DISPLAY
else
    for n in $(seq 1 30); do
        DISPLAY=$(grep -oE 'xserver listening on display :[0-9]+' weston.log | awk 'END {print $NF}')
        [ -z "$DISPLAY" ] || break
        kill -0 "$weston"
        sleep 1
    done
    : "${DISPLAY:?Weston did not start Xwayland}"
fi
export DISPLAY
xdpyinfo -queryExtensions | grep -E 'DRI3|Present'
glxinfo -B | tee glxinfo.log
grep -iq '^OpenGL renderer string: virgl' glxinfo.log
# A GLX client can use direct rendering even if Xwayland itself fell back.
# Require Xwayland to have opened the very same guest DRM device as Venus.
pid=$(pgrep -n -u "$(id -u)" -x Xwayland)
readlink /proc/"$pid"/fd/* | grep -E '^/dev/dri/renderD[0-9]+$'
for size in '1920 1080' '3840 2160'; do
    timeout 45s ./venus-dri3-xcb $size
done

# Verify stock X11 WSI, not only the explicit Vulkan/DRI3 oracle. A real file
# descriptor must traverse the X11 socket; a PutImage fallback cannot do this.
VK_LOADER_DRIVERS_SELECT='*virtio*' timeout 45s strace -qq -f -yy -s 96 \
    -e trace=connect,sendmsg -o vkcube.strace vkcube --c 30 >vkcube.log 2>&1
cat vkcube.log
grep -iq Venus vkcube.log
python3 - vkcube.strace <<'PY'
import re
import sys

connected = set()
with open(sys.argv[1], encoding='utf-8') as trace:
    for line in trace:
        connection = re.search(r'connect\(\d+<([^>]+)>,.*sun_path=.*\.X11-unix/X\d+.*= 0$', line)
        if connection:
            connected.add(connection.group(1))
        transfer = re.search(r'sendmsg\(\d+<([^>]+)>,.*SCM_RIGHTS', line)
        if transfer and transfer.group(1) in connected:
            print(f'PASS stock Vulkan X11 WSI SCM_RIGHTS on {transfer.group(1)}: {line.strip()[:200]}')
            break
    else:
        sys.exit('no stock Vulkan WSI fd transfer on a connected X11 socket')
PY
'''


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--slot', required=True, type=int, choices=range(1, 7))
    parser.add_argument('--host', default='kvmhost')
    parser.add_argument('--blob', type=Path, required=True)
    parser.add_argument('--frontend', type=Path, required=True, help='ps5_wayland checkout')
    parser.add_argument('--frontend-ref', required=True)
    parser.add_argument('--seed-local', type=Path, help='override the canonical seed with a checkout-relative image')
    parser.add_argument('--output', type=Path, required=True, help='new evidence log path')
    parser.add_argument('--exploratory-test-blob', action='store_true')
    parser.add_argument('--rootful-xwayland', action='store_true', help='compare the fixture against a fullscreen rootful Xwayland server')
    parser.add_argument('--plain-venus-only', action='store_true', help='run only plain 4 KiB Vulkan host-visible allocate/map with Direct disabled')
    args = parser.parse_args()
    if args.seed_local is not None and (args.seed_local.is_absolute() or '..' in args.seed_local.parts):
        parser.error('--seed-local must be inside this checkout')
    args.ssh_port = ci.mgmt_port(args.slot) + 2
    ref = subprocess.check_output(['git', '-C', str(args.frontend), 'rev-parse', '--verify', args.frontend_ref + '^{commit}'], text=True).strip()
    key = ci.default_key()
    args.output.parent.mkdir(parents=True, exist_ok=True)
    evidence = args.output.open('x', buffering=1)
    print(f'frontend={ref} blob={args.blob} slot={args.slot}', file=evidence)

    def record(step, proc):
        print(f'=== {step}: rc={proc.returncode} ===', file=evidence)
        print(proc.stdout, proc.stderr, sep='', file=evidence)
        proc.check_returncode()
        return proc.stdout

    def guest(step, command, timeout=120, text=None):
        return record(step, subprocess.run(ci.guest_ssh_argv(args, key, command), input=text,
                                            capture_output=True, text=True, timeout=timeout))

    original_follower = ci.follower_command
    original_mgmt = ci.management
    original_boot = ci.k6.boot_command
    original_make_args = ci.make_args

    def make_args(opts):
        boot = original_make_args(opts)
        # k6's stage-inputs already authenticates and places the canonical
        # /root/klkl/images/cidata.img in the slot's lkl-inputs directory.
        boot.seed_local = args.seed_local
        return boot

    def follow(opts, names):
        return (f'mkdir -p {SERVER}; '
                f'daemon -f -p {SERVER}/gpud.pid -o {SERVER}/gpud.log env '
                f'PS5WL_GPUD_TEST_VIRGL=1 EGL_PLATFORM=surfaceless '
                'MESA_LOADER_DRIVER_OVERRIDE=zink GALLIUM_DRIVER=zink LIBGL_ALWAYS_SOFTWARE=true '
                f'VK_DRIVER_FILES={ICD} '
                f'{PEER} {SERVER}/gpu-0 {SERVER}/render; '
                f'for n in 1 2 3 4 5; do test -S {SERVER}/gpu-0 && break; sleep 1; done; '
                f'test -S {SERVER}/gpu-0 && ' + original_follower(opts, names))

    def manage(slot, host, command, timeout):
        if f'{PEER} {SERVER}/gpu-0' in command:
            record('install native FreeBSD GPU prerequisites', original_mgmt(slot, host, NATIVE_SETUP, 600))
            manage_argv = ['ssh', '-J', host, '-p', str(ci.mgmt_port(slot)), '-i', str(key),
                           '-o', 'BatchMode=yes', '-o', 'IdentitiesOnly=yes', '-o', 'StrictHostKeyChecking=no',
                           '-o', 'UserKnownHostsFile=/dev/null', 'root@127.0.0.1']
            unpack = f'mkdir -p {STAGE} && tar -xf - -C {STAGE}'
            with subprocess.Popen(['git', '-C', str(args.frontend), 'archive', ref,
                                   'gpu-server', 'deps/versions.lock.json', 'common/ps5log'], stdout=subprocess.PIPE) as archive:
                record('stage matched gpud', subprocess.run([*manage_argv, unpack], stdin=archive.stdout,
                                                             capture_output=True, text=True, timeout=90))
                if archive.wait():
                    raise SystemExit('frontend source export failed')
            build = f'cd {STAGE} && env PS5WL_BUILD_ENV=1 JOBS=4 python3 gpu-server/build.py host --virgl-gl'
            record('native FreeBSD gpud build', original_mgmt(slot, host, build, 600))
            started = original_mgmt(slot, host, command, timeout)
            record('matched gpud startup', started)
            # Initialize native EGL ahead of the core's bounded capset probe.
            preflight = f'python3 -c {shlex.quote(NATIVE_VIRGL_PROBE)} {SERVER}/gpu-0'
            preflight += f' || {{ tail -80 {SERVER}/gpud.log; exit 1; }}'
            record('matched gpud VirGL capsets and retirement preflight', original_mgmt(slot, host, preflight, 40))
            return started
        return original_mgmt(slot, host, command, timeout)

    ci.make_args = make_args
    ci.follower_command = follow
    ci.management = manage
    ci.k6.boot_command = lambda *a, **kw: (original_boot(*a, **kw) +
                                           f' --no-oracle --gpu {SERVER} gpu-0 --gpu-virgl --gpu-require-server')
    up = ['up', '--slot', str(args.slot), '--host', args.host, '--tier', '14', '--blob', str(args.blob),
          '--memory-mib', '3072', '--disk-size', '8G']
    if args.exploratory_test_blob:
        up.append('--exploratory-test-blob')
    if ci.main(up):
        raise SystemExit('stock Ubuntu GPU boot failed')
    source = subprocess.check_output(['git', '-C', str(args.frontend), 'show', f'{ref}:{SOURCE}'], text=True)
    guest('install stock guest graphics tools', GUEST, timeout=900)
    directory = guest('stage guest fixture', 'd=$(mktemp -d /tmp/lkl-dri3.XXXXXXXX); cat > "$d/venus-dri3-xcb.c"; printf "%s" "$d"', text=source)
    if not re.fullmatch(r'/tmp/lkl-dri3\.[A-Za-z0-9]+', directory):
        raise SystemExit(f'invalid guest fixture directory: {directory!r}')
    try:
        shell = ('LKL_DRI3_PLAIN_ONLY=1\n' if args.plain_venus_only else
                 ('LKL_DRI3_ROOTFUL=1\n' if args.rootful_xwayland else '')) + RUN
        guest('stock Venus / VirGL plain 4 KiB host memory' if args.plain_venus_only else
              'stock Venus / VirGL / Xwayland oracle',
              'sh -s -- ' + shlex.quote(directory), timeout=170, text=shell)
        print('PASS stock guest Venus plain 4 KiB host-visible allocate/map with Direct disabled'
              if args.plain_venus_only else
              'PASS stock guest Venus PRIME, VirGL, Xwayland DRI3/Present and X11 WSI '
              f'({"rootful" if args.rootful_xwayland else "rootless"})', file=evidence)
    finally:
        stats = original_mgmt(args.slot, args.host, f'tail -80 {SERVER}/gpud.log; /home/builder/lkl-kernel/tools/lklctl/lklctl gpu stats', 30)
        print(f'=== matched gpud and core counters ===\n{stats.stdout}\n{stats.stderr}', file=evidence)
        evidence.close()


if __name__ == '__main__':
    sys.exit(main())
