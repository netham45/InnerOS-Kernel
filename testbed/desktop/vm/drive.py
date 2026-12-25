#!/usr/bin/env python3
"""What run.py and game.py do in the FreeBSD VM: the compositor, the core and the guest's boot, keys and pointer, the picture on the television, commands in
the guest, samples of the GPU queue. sys.argv: CONFIG RUN."""
import json
import os
import re
import shlex
import shutil
import signal
import socket
import struct
import subprocess
import sys
import threading
import time
import zlib
from pathlib import Path

CONFIG = json.loads(Path(sys.argv[1]).read_text())
RUN = Path(sys.argv[2])
TB = Path('/home/builder/tb')
SERVER = Path('/var/run/tb')
CORE, FRONTEND = TB / CONFIG['core'], TB / CONFIG['frontend']
CTL = str(CORE / 'lklctl')
USER, UID = 'bazzite', 1000
KEY = '/root/guest_key'
SSH = ['ssh', '-i', KEY, '-o', 'BatchMode=yes', '-o', 'StrictHostKeyChecking=no', '-o', 'UserKnownHostsFile=/dev/null', '-o', 'LogLevel=ERROR',
       '-o', 'ConnectTimeout=10', '-o', 'ServerAliveInterval=5', '-o', 'ServerAliveCountMax=4', '-o', 'ControlMaster=auto',
       '-o', 'ControlPath=/var/run/tb/ssh-%r', '-o', 'ControlPersist=60', f'{USER}@127.0.0.1']
ENV = (f'export XDG_RUNTIME_DIR=/run/user/{UID} DBUS_SESSION_BUS_ADDRESS=unix:path=/run/user/{UID}/bus; '
       "export $(systemctl --user show-environment | grep -E '^(WAYLAND_DISPLAY|DISPLAY|XAUTHORITY)='); ")

# Linux key codes
ESC, EQUAL, MINUS, TAB, W, ENTER, META, ALT, ZERO, SPACE, F4, LEFT, RIGHT, SHIFT, D = \
    1, 13, 12, 15, 17, 28, 125, 56, 11, 57, 62, 105, 106, 42, 32
EV_KEY, EV_ABS = 1, 3


class Dead(Exception):
    """The session can't go on: the picture is judged from what was collected so far."""


def sh(argv, timeout=30, check=False, **kw):
    r = subprocess.run(argv, capture_output=True, text=True, timeout=timeout, **kw)
    if check and r.returncode:
        raise SystemExit(f'{shlex.join(map(str, argv))[:300]}: {r.returncode}\n{r.stdout[-1500:]}{r.stderr[-1500:]}')
    return r


def spawn(name, argv, log, env=None):
    out = open(RUN / log, 'ab')
    p = subprocess.Popen(list(map(str, argv)), stdin=subprocess.DEVNULL, stdout=out, stderr=out, env={**os.environ, **(env or {})}, start_new_session=True)
    children[name] = p
    return p


def wait_for(what, test, seconds, every=0.5):
    end = time.monotonic() + seconds
    while time.monotonic() < end:
        if test():
            return True
        time.sleep(every)
    raise Dead(f'{what}: not within {seconds} s')


def guest(command, timeout=30):
    """A command in the desktop session. Text, or None when it failed or didn't answer (a hung guest must not hang the check)."""
    try:
        r = sh([*SSH, ENV + command], timeout=timeout)
    except subprocess.TimeoutExpired:
        return None
    return r.stdout if r.returncode == 0 else None


# ---- the picture ---------------------------------------------------------------------------------------------------
def picture():
    """What the television shows, the cursor included: (width, height, RGB bytes of every fourth pixel both ways)."""
    with socket.socket(socket.AF_UNIX) as s:
        s.settimeout(20)
        try:
            s.connect(str(SERVER / 'screen'))
            with s.makefile('rb') as f:
                w, h, _ = map(int, f.readline().split())
                data = f.read(w * h * 3)
        except (OSError, ValueError):
            return None
    return (w, h, data) if len(data) == w * h * 3 else None


def lit(shot):
    """The share of pixels that aren't black."""
    data = shot[2]
    dark = sum(1 for i in range(0, len(data), 12) if data[i] < 8 and data[i + 1] < 8 and data[i + 2] < 8)
    return 1 - dark / (len(data) // 12)


def differs(a, b):
    """The share of pixels that differ."""
    if a[:2] != b[:2]:
        return 1.0
    x, y, n = a[2], b[2], len(a[2]) // 3
    return 0.0 if x == y else sum(1 for i in range(0, len(x), 3) if x[i:i + 3] != y[i:i + 3]) / n


def save_png(shot, path):
    w, h, data = shot
    raw = b''.join(b'\0' + data[y * w * 3:(y + 1) * w * 3] for y in range(h))
    chunk = lambda kind, body: struct.pack('>I', len(body)) + kind + body + struct.pack('>I', zlib.crc32(kind + body))
    path.write_bytes(b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', struct.pack('>IIBBBBB', w, h, 8, 2, 0, 0, 0)) +
                     chunk(b'IDAT', zlib.compress(raw, 6)) + chunk(b'IEND', b''))


# ---- input ----------------------------------------------------------------------------------------------------------
def post(device, *events):
    sh([CTL, 'input', device, *map(str, events)], timeout=20)


def keys(*codes, hold=0.05):
    """The keys pressed together, in order, and let go in reverse."""
    for code in codes:
        post('keyboard', EV_KEY, code, 1)
        time.sleep(0.02)
    time.sleep(hold)
    for code in reversed(codes):
        post('keyboard', EV_KEY, code, 0)
        time.sleep(0.02)


def move(x, y, steps=8):
    """The pointer goes to (x, y), shares of the screen, in steps."""
    global pointer
    x0, y0 = pointer
    for n in range(1, steps + 1):
        px, py = x0 + (x - x0) * n / steps, y0 + (y - y0) * n / steps
        post('tablet', EV_ABS, 0, int(px * 32767), EV_ABS, 1, int(py * 32767))
        time.sleep(0.03)
    pointer = (x, y)


def click(x, y):
    move(x, y)
    post('tablet', EV_KEY, 272, 1)
    time.sleep(0.05)
    post('tablet', EV_KEY, 272, 0)


# ---- samples --------------------------------------------------------------------------------------------------------
def gpu_stats():
    try:
        r = sh([CTL, 'gpu', 'stats'], timeout=20)
        return json.loads(r.stdout.splitlines()[0])
    except (subprocess.TimeoutExpired, IndexError, json.JSONDecodeError):
        return None


def debugger():
    """One lldb for the session. Its first look reads the symbols, which takes seconds; the later ones are over in a moment."""
    children['lldb'] = subprocess.Popen(['lldb', '--no-use-colors', str(FRONTEND / 'compositor')], stdin=subprocess.PIPE, stdout=open(RUN / 'lldb.log', 'wb'),
                                        stderr=subprocess.STDOUT, start_new_session=True)
    look_inside(120)


def look_inside(seconds):
    """When the compositor with gpud stood, and what each of its threads was doing."""
    log, lldb = RUN / 'lldb.log', children['lldb']
    start, stopped, end = log.stat().st_size, None, time.monotonic() + seconds
    lldb.stdin.write(f'process attach --pid {children["compositor"].pid}\nthread backtrace all\ndetach\n'.encode())
    lldb.stdin.flush()
    while time.monotonic() < end:
        said = log.read_bytes()[start:].decode(errors='replace')
        if not stopped and re.search(r'Process \d+ stopped', said):
            stopped = time.time()
        if re.search(r'Process \d+ detached', said):
            return stopped, said
        time.sleep(0.05)
    return None, ''


def stacks():
    """No GPU request came back for 2 s: what every thread of the compositor with gpud does (at most 20 times in a session)."""
    n = len(list(RUN.glob('standstill-*.txt')))
    if n < 20 and children['compositor'].poll() is None:
        stopped, said = look_inside(60)
        if stopped:
            (RUN / f'standstill-{n + 1}.txt').write_text(f'{stopped:.1f}\nthread backtrace all\n{said}')


def sampler():
    recording = threading.Thread()
    with open(RUN / 'stats.jsonl', 'a') as out:
        while not stopping.wait(1):
            row = {'t': round(time.time(), 2), 'gpu': gpu_stats()}
            try:
                row['pool'] = (SERVER / 'pool.stat').read_text().split()
            except OSError:
                pass
            out.write(json.dumps(row) + '\n')
            out.flush()
            stats.append(row)
            standing = [r['gpu'] for r in stats[-3:] if r['gpu']]
            if len(standing) == 3 and len({g['resp_ok'] + g['resp_err'] for g in standing}) == 1 and all(waiting(g) > 0 for g in standing):
                if not recording.is_alive():
                    recording = threading.Thread(target=stacks, daemon=True)
                    recording.start()


def waiting(g):
    """Requests in the GPU queue without an answer. Cursor commands are answered without the response counters (do_cursor)."""
    return g['requests'] - g['resp_ok'] - g['resp_err'] - g['cursor_requests']


def jammed():
    """Requests the guest's GPU queue has waited on for 30 s without a single one coming back."""
    recent = [r for r in stats[-31:] if r['gpu']]
    if len(recent) < 25 or recent[-1]['t'] - recent[0]['t'] < 28:
        return False
    answered = {r['gpu']['resp_ok'] + r['gpu']['resp_err'] for r in recent}
    return len(answered) == 1 and all(waiting(r['gpu']) > 0 for r in recent)


# ---- steps ----------------------------------------------------------------------------------------------------------
def step(name, action, changes=True, settle=1.0, seconds=25):
    """Runs one action and waits for the picture to change; a screenshot and a row in steps.jsonl either way."""
    global count, last_shot, still
    count += 1
    before, start = picture() or last_shot, time.time()
    row = {'n': count, 't': round(start, 2), 'step': name, 'ring': (RUN / 'core-ring.log').stat().st_size}
    value = action()
    if value is not None:
        row['result'] = str(value).strip()[:200]
    shot = None
    if changes:
        end = time.monotonic() + seconds
        while time.monotonic() < end:
            time.sleep(0.5)
            shot = picture()
            if shot and before and differs(before, shot) > 0.002:
                row['changed_s'] = round(time.time() - start, 1)
                break
        else:
            row['stopped'] = True
    time.sleep(settle)
    shot = picture() or shot
    if shot:
        last_shot = shot
        row['lit'] = round(lit(shot), 3)
        save_png(shot, RUN / 'shots' / f'{count:03d}-{re.sub("[^a-z0-9]+", "-", name.lower())}.png')
    pids = (guest('for p in kwin_wayland plasmashell Xwayland; do echo $p $(pgrep -u 1000 -o -x $p); done', 20) or '').split('\n')
    row['pids'] = dict(p.split() for p in pids if len(p.split()) == 2)
    if not row['pids']:
        row['guest_silent'] = True
    with open(RUN / 'steps.jsonl', 'a') as out:
        out.write(json.dumps(row) + '\n')
    print(json.dumps(row), flush=True)
    if jammed():
        raise Dead('the GPU command queue stopped answering')
    if row.get('stopped') and row.get('guest_silent'):
        raise Dead('the picture stopped and the guest does not answer')
    if changes:
        still = still + 1 if row.get('stopped') else 0
        if still == 3:
            raise Dead('the picture has not changed in three steps')
    return value


def app(name, command):
    """Starts a program the way the menu does: its own unit of the user's service manager."""
    return lambda: guest(f'systemd-run --user --quiet --collect --unit=dg-{name} {command} && echo started', 40) or 'NOT STARTED'


def close(*names):
    # one by one: systemctl stops nothing when one of the units has already ended
    return lambda: guest('; '.join(f'systemctl --user stop dg-{n}.service' for n in names) + '; true', 60) and None


def mode(size):
    def act():
        out = guest('kscreen-doctor -j', 30)
        try:
            output = next(o for o in json.loads(out)['outputs'] if o['connected'])
            w, h = map(int, size.split('x'))
            ident = next(m['id'] for m in output['modes'] if m['size'] == {'width': w, 'height': h})
        except (TypeError, StopIteration, json.JSONDecodeError, KeyError) as error:
            return f'no mode {size}: {error!r} {str(out)[:300]}'
        guest(f'kscreen-doctor output.{output["name"]}.mode.{ident}', 60)
        return size
    return act


def cursor():
    """The pointer is on the picture: it goes between two places at the left edge, and each looks different with it and without it."""
    places, shots = ((0.05, 0.3), (0.05, 0.7)), []
    for place in places:
        move(*place)
        time.sleep(1)
        shots.append(picture())
    if None in shots or shots[0][:2] != shots[1][:2]:
        return 'no picture'
    w, h, _ = shots[0]
    seen = []
    for x, y in places:
        cut = [b''.join(s[2][(row * w + int(x * w) - 3) * 3:(row * w + int(x * w) + 9) * 3] for row in range(int(y * h) - 3, int(y * h) + 9)) for s in shots]
        seen.append(cut[0] != cut[1])
    return 'cursor shown' if all(seen) else 'NO CURSOR'


def switcher():
    post('keyboard', EV_KEY, ALT, 1)
    for _ in range(4):
        keys(TAB)
        time.sleep(0.6)
    save('switcher')
    post('keyboard', EV_KEY, ALT, 0)


def save(name):
    shot = picture()
    if shot:
        save_png(shot, RUN / 'shots' / f'{count:03d}-{name}.png')


def zoom_in():
    for _ in range(4):
        keys(META, EQUAL)
        time.sleep(0.4)
    move(0.2, 0.2)
    move(0.8, 0.7, 16)


def zoom_out():
    for _ in range(5):
        keys(META, MINUS)
        time.sleep(0.4)


def resize_windows():
    """Tiles the active window left, right and back: every size is a new set of buffers."""
    for key in (LEFT, RIGHT, LEFT, RIGHT):
        keys(META, key)
        time.sleep(0.8)


def follow_log():
    """The compositor's log, which it serves on port 9530 as on the console."""
    while not stopping.is_set():
        try:
            with socket.create_connection(('127.0.0.1', 9530), 5) as s, open(RUN / 'gpud.log', 'ab') as out:
                s.settimeout(None)
                while data := s.recv(65536):
                    out.write(data)
                    out.flush()
            return
        except OSError:
            time.sleep(0.2)


# ---- the machine ----------------------------------------------------------------------------------------------------
def room_for_guest(mib):
    """The core takes the guest's memory in 16 KiB pieces, the console's mapping unit, only while there are free ones: the file cache goes
    first, pushed out by a program that takes the memory and ends."""
    for _ in range(5):
        whole = sum((int(m[1]) + int(m[2])) * (int(m[0]) << 10) for m in
                    re.findall(r'^\s*\d+ \(\s*(\d+)K\)\s*\|\s*(\d+)\s*\|\s*(\d+)', sh(['sysctl', '-n', 'vm.phys_free'], check=True).stdout, re.M)
                    if int(m[0]) >= 16)
        print(f'free in pieces of 16 KiB or more: {whole >> 20} MiB', flush=True)
        if whole >> 20 > mib + 256:
            return
        sh(['sync'])
        pages = sum(int(sh(['sysctl', '-n', f'vm.stats.vm.v_{k}_count'], check=True).stdout) for k in ('free', 'inactive', 'laundry'))
        sh([sys.executable, '-c', f'import mmap; m = mmap.mmap(-1, {pages * 4096 - (200 << 20)})\nfor at in range(0, len(m), 4096): m[at] = 1'], timeout=180)
        time.sleep(1)
    raise Dead(f'no room for {mib} MiB of guest memory in whole 16 KiB pieces')


def disks():
    # The installed Bazzite disk stays as it is: writes go to a sparse file over it.
    size = int(sh(['diskinfo', '/dev/vtbd2'], check=True).stdout.split()[2])
    with open(RUN / 'upper.img', 'wb') as f:
        f.truncate(size)
    with open(RUN / 'swap.img', 'wb') as f:
        f.truncate(CONFIG['swap_mib'] << 20)
    os.chmod(RUN / 'swap.img', 0o600)
    sh(['kldload', '-n', 'geom_union'], check=True)
    md = sh(['mdconfig', '-a', '-t', 'vnode', '-f', str(RUN / 'upper.img')], check=True).stdout.strip()
    sh(['gunion', 'create', f'/dev/{md}', '/dev/vtbd2'], check=True)
    return f'/dev/{md}-vtbd2.union', RUN / 'swap.img'


def boot(disk, load=True):
    c, (root, swap) = CONFIG, disk
    shutil.rmtree(SERVER, ignore_errors=True)
    SERVER.mkdir(parents=True)
    (RUN / 'shots').mkdir(parents=True, exist_ok=True)
    sh(['sysctl', f'kern.corefile={RUN}/%N.core'], check=True)
    # The television's loudspeaker: the core plays into a PulseAudio server, on the console our compositor's own, here FreeBSD's.
    spawn('pulse', ['pulseaudio', '-n', '--daemonize=no', '--use-pid-file=no', '--exit-idle-time=-1', '-L', 'module-null-sink sink_name=tv rate=48000',
                    '-L', f'module-native-protocol-unix socket={SERVER}/pulse auth-anonymous=1'], 'pulse.log')
    mesa = FRONTEND / 'mesa'
    # As on the console: one process shows the picture and serves the guest's GPU.
    shutil.rmtree(FRONTEND / 'data', ignore_errors=True)       # the shader cache: the first login after an update has none
    (FRONTEND / 'data').mkdir()
    (SERVER / 'session.conf').write_text(f'sock.dir={SERVER}\nresult.path={RUN}/session-result.json\n')
    (SERVER / 'pad').write_bytes(bytes(16))                 # no controller plugged in (bed/sony.c)
    layer = str(FRONTEND / 'layer/libtb_pool_layer.so')
    preload = layer
    if 'relaunch' in c['parts']:
        sh(['cc', '-O2', '-shared', '-fPIC', '-o', str(RUN / 'freeze.so'), str(Path(__file__).with_name('freeze.c'))], check=True, timeout=60)
        preload = f'{layer}:{RUN}/freeze.so'
    spawn('compositor', [FRONTEND / 'compositor'], 'compositor-stderr.log', {
        'LD_LIBRARY_PATH': str(mesa / 'lib'), 'EGL_PLATFORM': 'surfaceless', 'MESA_LOADER_DRIVER_OVERRIDE': 'zink', 'GALLIUM_DRIVER': 'zink',
        'LIBGL_ALWAYS_SOFTWARE': 'true', 'VK_DRIVER_FILES': str(mesa / 'share/vulkan/icd.d/lvp_icd.x86_64.json'),
        'VK_ADD_LAYER_PATH': str(FRONTEND / 'layer'), 'VK_INSTANCE_LAYERS': 'VK_LAYER_TESTBED_pool', 'PS5WL_VULKAN_LIBRARY': layer, 'LD_PRELOAD': preload,
        'TB_FREEZE': str(SERVER / 'freeze'),
        'TB_POOL_CAP_MIB': str(c['host_mib']), 'TB_POOL_STAT': str(SERVER / 'pool.stat'), 'PS5WL_GPUD_TEST_VIRGL': '1',
        'VTEST_SOCKET_NAME': str(SERVER / 'gpu-0'), 'PS5WL_SESSION_CONFIG': str(SERVER / 'session.conf'), 'BED_DISPLAY': c['display'],
        'BED_SCREEN': str(SERVER / 'screen'), 'BED_READY': str(SERVER / 'ready'), 'BED_HALTED': str(SERVER / 'halted'), 'BED_PAD': str(SERVER / 'pad'), 'BED_BRIDGE': str(SERVER / 'bridge')})
    threading.Thread(target=follow_log, daemon=True).start()
    wait_for('the compositor', (SERVER / 'ready').exists, 60)
    debugger()
    wait_for('its GPU server', (SERVER / 'gpu-0').exists, 20)
    wait_for('its display', (SERVER / 'wayland-0').exists, 20)
    with open(RUN / 'boot.log', 'a') as log:
        subprocess.run([sys.executable, str(TB / 'testbed/vm/preflight.py'), str(SERVER / 'gpu-0')], stdout=log, stderr=log, check=True, timeout=120)

    sh(['install', '-m', '600', str(CORE / 'lkl-core.bin'), '/boot/modules/lkl-core.bin'], check=True)
    if load:
        sh(['kldload', str(CORE / 'lkl_loader.ko')], check=True, timeout=60)
    sh([CTL, 'init'], check=True, timeout=60)
    spawn('ring', [CTL, 'logs', '--follow', '--output', RUN / 'core-ring.log'], 'follower.log')
    if c['pads']:
        sh(['cc', '-O2', '-w', f'-I{CORE}/include', f'-I{TB}/testbed/desktop/bed', '-o', str(RUN / 'pads'), str(Path(__file__).with_name('pads.c'))], check=True, timeout=60)
        spawn('pads', [RUN / 'pads', SERVER / 'bridge'], 'pads.log')
    wait_for('the sound server', (SERVER / 'pulse').exists, 20)
    argv = [CTL, 'boot', '--ram-mib', c['guest_mib'], '--ncpus', c['guest_cpus'], '--cmdline', c['cmdline'], '--disk-rw', root,
            '--disk-rw', swap, '--disk-swap', '--disk-ro', '/dev/vtbd3', '--mount-root', '--root-disk', '0', '--root-fstype', 'ext4', '--early-mounts',
            '--newroot', '/newroot', '--init', '/sbin/init', '--init-env', 'SYSTEMD_LOG_TARGET=kmsg', '--netdev', '--net-address', '10.0.2.15', '--snd', SERVER, 'pulse',
            '--fastcall', '--no-oracle', '--gpu', SERVER, 'gpu-0', '--gpu-virgl', '--gpu-require-server',
            '--gpu-region-mib', c['guest_mib'] + c['host_mib'], '--gpu-scanout', c['display'], '--gpu-display', SERVER, 'wayland-0']
    for mount in c['mounts']:
        argv += ['--xmount', mount]
    if c['pads']:
        argv.append('--pad-input')
    room_for_guest(c['guest_mib'])
    r = sh(list(map(str, argv)), timeout=600)
    with open(RUN / 'boot.log', 'a') as log:
        log.write(f'{shlex.join(map(str, argv))}\n{r.stdout}{r.stderr}BOOT={r.returncode}\n')
    if r.returncode:
        raise Dead(f'boot failed: {r.returncode}')
    time.sleep(1)
    if not re.search(r'shmem_init ok .* single_groups=0\n', (RUN / 'core-ring.log').read_text(errors='replace')):
        raise Dead('the guest memory is not in 16 KiB pieces: gpud, built as for the console, refuses it')


def halt():
    result = {}
    snapshot = sh([CTL, 'snapshot', 'core'], timeout=60)
    (RUN / 'core-snapshot.json').write_text(snapshot.stdout)
    exited = lambda: re.search(r'"proc_pid1_exits":[1-9]', sh([CTL, 'snapshot', 'core'], timeout=60).stdout) is not None
    started = time.monotonic()
    sh([CTL, 'spawn', '/usr/bin/systemctl', 'poweroff'], timeout=60)
    try:
        wait_for('poweroff', exited, 90, 1)
        result['poweroff_s'] = round(time.monotonic() - started, 1)
    except Dead:
        result['poweroff_s'] = None
    for name, argv in (('halt', [CTL, 'halt']), ('reset', [CTL, 'reset']), ('unload', ['kldunload', 'lkl_loader'])):
        if name == 'unload' and 'ring' in children:         # it holds the device open
            children['ring'].terminate()
            children['ring'].wait(20)
        try:
            r = sh(argv, timeout=120)
            result[name] = r.returncode
            if r.returncode:
                result[name + '_text'] = (r.stdout + r.stderr)[-500:]
        except subprocess.TimeoutExpired:
            result[name] = 'timeout'
        time.sleep(1)
    (RUN / 'halt.json').write_text(json.dumps(result))
    return result


def collect():
    for name, command in (('guest-journal.txt', 'journalctl -b --no-pager -o short-monotonic'),
                          ('guest-coredumps.txt', 'coredumpctl list --no-pager --since "$(uptime -s)"'),
                          ('guest-versions.txt', 'cat /etc/os-release; rpm -q kwin plasma-workspace mesa-dri-drivers qt6-qtbase steam; glxinfo -B; free -m; '
                                                 'cat /proc/cmdline')):
        (RUN / name).write_text(guest(command + '; true', 60) or '')


def memory():
    text = guest("awk '/MemTotal|MemFree|MemAvailable|SwapFree|SwapTotal|^Shmem:|Slab|Unevictable/ {print $1, $2}' /proc/meminfo", 20)
    return dict((k.rstrip(':'), int(v)) for k, v in (line.split() for line in (text or '').splitlines()))


children, stats, stopping = {}, [], threading.Event()
count, still, last_shot, pointer = 0, 0, None, (0.5, 0.5)
