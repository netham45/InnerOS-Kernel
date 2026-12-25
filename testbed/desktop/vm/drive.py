#!/usr/bin/env python3
"""FreeBSD slot VM, as root: one desktop session on the full stack, from boot to halt (testbed/desktop/check.py runs it).

    drive.py CONFIG.json RUN

CONFIG names the built pieces, the sizes and the guest's boot recipe. RUN collects what check.py judges:
  steps.jsonl      every step: when, what, how long until the picture changed (or that it did not), which programs died
  stats.jsonl      every 2 s: the core's GPU counters (lklctl gpu stats), the pool layer's, guest MemAvailable
  shots/NNN-*.png  what the television shows after each step, the cursor included (quarter size)
  guest-blocks.txt the guest's free 2 MiB blocks and memory pressure around the overview
  core-ring.log gpud.log boot.log halt.json guest-journal.txt guest-coredumps.txt
Input goes through the core's virtio-input devices, as the console's keyboard and mouse do. Nothing in the guest is replaced."""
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


def stacks():
    """No GPU request came back for 4 s: what every thread of the compositor with gpud waits for (at most 5 times in a session)."""
    n = len(list(RUN.glob('standstill-*.txt')))
    if n < 5 and children['compositor'].poll() is None:
        r = sh(['lldb', '-b', '-p', str(children['compositor'].pid), '-o', 'thread backtrace all', '-o', 'detach'], timeout=180)
        (RUN / f'standstill-{n + 1}.txt').write_text(f'{time.time():.1f}\n{r.stdout}{r.stderr}')


def sampler():
    recording = threading.Thread()
    with open(RUN / 'stats.jsonl', 'a') as out:
        while not stopping.wait(2):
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
                if not recording.is_alive():        # beside the samples: attaching takes seconds
                    recording = threading.Thread(target=stacks, daemon=True)
                    recording.start()


def waiting(g):
    """Requests in the GPU queue without an answer. Cursor commands are answered without the response counters (do_cursor)."""
    return g['requests'] - g['resp_ok'] - g['resp_err'] - g['cursor_requests']


def jammed():
    """Requests the guest's GPU queue has waited on for 30 s without a single one coming back."""
    recent = [r for r in stats[-16:] if r['gpu']]
    if len(recent) < 15:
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


def guest_blocks(round_number, when):
    text = guest("grep Movable /proc/buddyinfo; grep -E '^(allocstall_movable|compact_stall|compact_fail|compact_success|pgmigrate_fail) ' /proc/vmstat; "
                 "grep -E '^(MemFree|Cached|AnonPages|SwapFree):' /proc/meminfo; c=/sys/fs/cgroup$(cut -d: -f3- /proc/$(pgrep -x kwin_wayland)/cgroup); "
                 "echo memory.max $(cat $c/memory.max); cat $c/memory.events", 20)
    with open(RUN / 'guest-blocks.txt', 'a') as out:
        out.write(f'== round {round_number}, {when} the overview\n{text}\n')


def desktop(round_number, big, small):
    first = round_number == 1
    if round_number == 2:                            # Steam runs since the first round
        step('a game takes all GPU memory', hold_heap, changes=False)
    step(f'cursor, {big}', cursor, changes=False)
    if first:
        step('Vulkan windows', vulkan_windows, changes=False)
        step('a program fills the GPU memory', full_heap, changes=False)
    step('open Konsole', app('konsole', "konsole -e bash -c 'while :; do date +%T.%N; ls -la --color /usr/bin | head -40; sleep 0.3; done'"), settle=3)
    step('open Dolphin', app('dolphin', 'dolphin /usr/share'), settle=3)
    step('tile the window', resize_windows)
    step('window switcher', switcher)
    step('zoom in', zoom_in, settle=2)
    step('zoom out', zoom_out, settle=2)
    guest_blocks(round_number, 'before')            # KWin makes its largest render targets here; the guest's GPU memory comes in 2 MiB blocks
    step('overview', lambda: keys(META, W), settle=2)
    guest_blocks(round_number, 'after')
    step('close the overview', lambda: keys(ESC), settle=1)
    if round_number == 2:
        step('the game gives it back', heap_held, changes=False)
    step('System Settings', app('settings', 'systemsettings kcm_kscreen'), settle=6)
    step(f'resolution {small}', mode(small), settle=6)
    step(f'cursor, {small}', cursor, changes=False)
    step('zoom in, small mode', zoom_in, settle=2)
    step('zoom out, small mode', zoom_out, settle=2)
    step('Spectacle', app('spectacle', 'spectacle --launchonly'), settle=5)
    step('screenshot', lambda: guest('spectacle --background --nonotify --fullscreen --output /tmp/dg.png && stat -c %s /tmp/dg.png', 60),
         changes=False)
    step(f'resolution {big}', mode(big), settle=6)
    if first:
        step('start Steam', app('steam', 'steam'), settle=20, seconds=120)
        step('a game asks for a GPU', games_gpu, changes=False)
    step('close System Settings and Spectacle', close('settings', 'spectacle'), settle=2)
    step('application menu', lambda: keys(META), settle=2)
    step('close the menu', lambda: keys(ESC), settle=1)
    step('close Dolphin and Konsole', close('dolphin', 'konsole'), settle=2)


def full_heap():
    """Before Steam takes its share: a program allocates until Venus refuses, and the device must work after that (gpu_pick.c --fill)."""
    with open('/root/gpu_pick', 'rb') as program:
        subprocess.run([*SSH, 'cat > gpu_pick && chmod +x gpu_pick'], stdin=program, timeout=30)
    out = (guest('timeout 120 ./gpu_pick --fill 2>/dev/null; echo "exit $?"', 150) or 'no answer').strip()
    untested = '"allocated_mib": 0,' in out         # no room for the first piece in this small VM: says nothing about the driver
    games['a full heap'] = {'passed': out.endswith('exit 0') or untested, 'untested': untested, 'said': out}
    return 'NOT TESTED, no room' if untested else out[-200:]


def vulkan_windows():
    """vkcube on Venus, X11 and Wayland, in a window and fullscreen: is the cube on the television (vulkan_windows.py)?"""
    from vulkan_windows import windows          # it uses this module's functions
    seen = windows()
    (RUN / 'vulkan-windows.json').write_text(json.dumps(seen, indent=1))
    return ', '.join(f'{name}: {"ok" if w["passed"] else "FAILED"}' for name, w in seen.items())


HOLD_S = 60


def hold_heap():
    """A game that takes all the GPU memory it gets and keeps it for HOLD_S seconds, while the desktop and Steam go on."""
    return guest("rm -f fill.json; systemd-run --user --quiet --collect --unit=dg-fill bash -c "
                 f"'./gpu_pick --fill {HOLD_S} > fill.new 2>/dev/null; echo exit $? >> fill.new; mv fill.new fill.json' && sleep 5 && pgrep -c gpu_pick", 60) or 'NOT STARTED'


def heap_held():
    out = (guest(f'for i in $(seq {HOLD_S + 60}); do [ -e fill.json ] && break; sleep 1; done; cat fill.json', HOLD_S + 90) or 'no answer').strip()
    games['a full heap while the desktop works'] = {'passed': out.endswith('exit 0'), 'said': out}
    (RUN / 'games-gpu.json').write_text(json.dumps(games, indent=1))
    return out[-300:]


def games_gpu():
    """Which Vulkan device a program gets, as Shadow of the Tomb Raider chooses (gpu_pick.c): on the desktop and in Steam's container, with Steam
    running; for 32-bit programs what Steam's own tool lists there."""
    container = '~/.local/share/Steam/steamrt64/pv-run.sh -- '
    for place, command in (('the desktop', './gpu_pick'), ("Steam's container", f'{container}./gpu_pick')):
        out = (guest(f'timeout 300 {command} 2>/dev/null; echo "exit $?"', 330) or 'no answer').strip()
        games[place] = {'passed': out.endswith('exit 0'), 'said': out}
    out = guest(f'timeout 300 {container}steam-runtime-system-info 2>/dev/null', 330) or '{}'
    try:
        details = json.loads(out)['architectures']['i386-linux-gnu']['graphics-details']['x11/vulkan']
        names = [d.get('name', '') for d in details.get('devices', [])]
    except (json.JSONDecodeError, KeyError) as error:
        names = [repr(error)]
    games["Steam's container, 32 bit"] = {'passed': bool(names) and 'Venus' in names[0], 'said': names}
    (RUN / 'games-gpu.json').write_text(json.dumps(games, indent=1))
    return ', '.join(f'{place}: {"ok" if g["passed"] else "FAILED"}' for place, g in games.items())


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


def spins():
    """Requests come and go by the thousand while no new frame appears: a program in the guest asks for something that never comes."""
    recent = [r for r in stats[-4:] if r['gpu']]
    if len(recent) < 4:
        return False
    a, b = recent[0], recent[-1]
    return b['gpu']['sc_frames'] == a['gpu']['sc_frames'] and b['gpu']['requests'] - a['gpu']['requests'] > 3000 * (b['t'] - a['t'])


def spin_evidence():
    """What KWin and gpud are doing, with what the guest's image has."""
    stacks()
    root = lambda command, seconds: guest(f"echo {USER} | sudo -S -p '' sh -c {shlex.quote(command)} 2>&1", seconds) or 'no answer'
    pid = (guest('pgrep -x kwin_wayland') or '').strip()
    (RUN / 'kwin-stacks.txt').write_text(
        root(f'command -v gdb eu-stack; for t in /proc/{pid}/task/*; do echo "== $t $(cat $t/comm) $(cat $t/syscall)"; cat $t/stack; done; top -H -b -n 1 -p {pid} | head -20', 40)
        + '\n' + root(f'if command -v gdb >/dev/null; then gdb -p {pid} -batch -ex "thread apply all bt"; else eu-stack -p {pid}; fi', 150))


def login():
    """Only the login: is the picture there and does it stay alive?"""
    end = time.monotonic() + (300 if CONFIG['force_order'] else 150)
    quiet = 0
    while time.monotonic() < end:
        time.sleep(2)
        if spins() or 'Illegal resource' in (RUN / 'gpud.log').read_text(errors='replace'):
            time.sleep(6)
            spin_evidence()
            raise Dead('KWin spins at login' if spins() else 'gpud skipped a command, KWin does not spin')
        shot = picture()
        quiet = quiet + 1 if shot and lit(shot) > 0.8 else 0
        if quiet >= 8:
            break
    else:
        raise Dead('no desktop, and nothing spins')
    if CONFIG['force_order']:
        queries(2, 60)


def queries(programs, seconds):
    """Programs in the guest that repeat KWin's order of commands (gl_queries.py), one after the other in each of `programs` loops."""
    guest_file = '/tmp/gl_queries.py'
    sh([*SSH, f'cat > {guest_file}'], input=Path(__file__).with_name('gl_queries.py').read_text(), check=True)
    loop = f'while [ $SECONDS -lt {seconds} ]; do python3 {guest_file} 2>&1 || break; done'
    running = [subprocess.Popen([*SSH, f'{ENV} {loop}'], stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
               for _ in range(programs)]
    said = []
    for program in running:
        try:
            said += program.communicate(timeout=seconds + 240)[0].splitlines()
        except subprocess.TimeoutExpired:
            program.kill()
            said.append('no end')
    lost = [int(line.split()[1]) for line in said if line.startswith('lost ')]
    illegal = (RUN / 'gpud.log').read_text(errors='replace').count('Illegal resource')
    (RUN / 'queries.json').write_text(json.dumps({'lost': lost, 'illegal': illegal, 'said': said}))
    print('queries lost by each program:', lost, 'illegal:', illegal, flush=True)
    if illegal or any(lost):
        raise Dead(f'{illegal} streams overtook the attach of their buffer (Illegal resource); {sum(lost)} of {64 * len(lost)} queries never got a result')
    if len(lost) != len(said) or not lost:
        raise Dead(f'the GL programs did not run: {said[-4:]}')


def contexts(rounds):
    """Zoom and tiling while a program makes and drops GL contexts without a pause."""
    step('open Konsole', app('konsole', "konsole -e bash -c 'while :; do date +%T.%N; ls -la --color /usr/bin | head -40; sleep 0.3; done'"), settle=3)
    step('open Dolphin', app('dolphin', 'dolphin /usr/share'), settle=3)
    step('contexts', app('contexts', "bash -c 'while :; do glxinfo -B; done'"), changes=False)
    for _ in range(rounds):
        step('tile the window', resize_windows)
        step('zoom in', zoom_in)
        step('zoom out', zoom_out)
    step('close everything', close('contexts', 'dolphin', 'konsole'), settle=2)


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
    mesa = FRONTEND / 'mesa'
    # As on the console: one process shows the picture and serves the guest's GPU.
    shutil.rmtree(FRONTEND / 'data', ignore_errors=True)       # the shader cache: the first login after an update has none
    (FRONTEND / 'data').mkdir()
    (SERVER / 'session.conf').write_text(f'sock.dir={SERVER}\nresult.path={RUN}/session-result.json\n')
    layer = str(FRONTEND / 'layer/libtb_pool_layer.so')
    preload = layer
    if c['force_order']:
        sh(['cc', '-O2', '-shared', '-fPIC', '-o', str(RUN / 'hold_order.so'), str(Path(__file__).with_name('hold_order.c'))], check=True, timeout=60)
        preload = f'{layer}:{RUN}/hold_order.so'
    if c.get('launches'):
        sh(['cc', '-O2', '-shared', '-fPIC', '-o', str(RUN / 'freeze.so'), str(Path(__file__).with_name('freeze.c'))], check=True, timeout=60)
        preload = f'{layer}:{RUN}/freeze.so'
    spawn('compositor', [FRONTEND / 'compositor'], 'compositor-stderr.log', {
        'LD_LIBRARY_PATH': str(mesa / 'lib'), 'EGL_PLATFORM': 'surfaceless', 'MESA_LOADER_DRIVER_OVERRIDE': 'zink', 'GALLIUM_DRIVER': 'zink',
        'LIBGL_ALWAYS_SOFTWARE': 'true', 'VK_DRIVER_FILES': str(mesa / 'share/vulkan/icd.d/lvp_icd.x86_64.json'),
        'VK_ADD_LAYER_PATH': str(FRONTEND / 'layer'), 'VK_INSTANCE_LAYERS': 'VK_LAYER_TESTBED_pool', 'PS5WL_VULKAN_LIBRARY': layer, 'LD_PRELOAD': preload,
        'TB_HOLD_LOG': str(RUN / 'hold.log'), 'TB_FREEZE': str(SERVER / 'freeze'),
        'TB_POOL_CAP_MIB': str(c['host_mib']), 'TB_POOL_STAT': str(SERVER / 'pool.stat'), 'PS5WL_GPUD_TEST_VIRGL': '1',
        'VTEST_SOCKET_NAME': str(SERVER / 'gpu-0'), 'PS5WL_SESSION_CONFIG': str(SERVER / 'session.conf'), 'BED_DISPLAY': c['display'],
        'BED_SCREEN': str(SERVER / 'screen'), 'BED_READY': str(SERVER / 'ready'), 'BED_HALTED': str(SERVER / 'halted')})
    threading.Thread(target=follow_log, daemon=True).start()
    wait_for('the compositor', (SERVER / 'ready').exists, 60)
    wait_for('its GPU server', (SERVER / 'gpu-0').exists, 20)
    wait_for('its display', (SERVER / 'wayland-0').exists, 20)
    with open(RUN / 'boot.log', 'a') as log:
        subprocess.run([sys.executable, str(TB / 'testbed/vm/preflight.py'), str(SERVER / 'gpu-0')], stdout=log, stderr=log, check=True, timeout=120)

    sh(['install', '-m', '600', str(CORE / 'lkl-core.bin'), '/boot/modules/lkl-core.bin'], check=True)
    if load:
        sh(['kldload', str(CORE / 'lkl_loader.ko')], check=True, timeout=60)
    sh([CTL, 'init'], check=True, timeout=60)
    spawn('ring', [CTL, 'logs', '--follow', '--output', RUN / 'core-ring.log'], 'follower.log')
    argv = [CTL, 'boot', '--ram-mib', c['guest_mib'], '--ncpus', c['guest_cpus'], '--cmdline', c['cmdline'], '--disk-rw', root,
            '--disk-rw', swap, '--disk-swap', '--mount-root', '--root-disk', '0', '--root-fstype', 'ext4', '--early-mounts',
            '--newroot', '/newroot', '--init', '/sbin/init', '--init-env', 'SYSTEMD_LOG_TARGET=kmsg', '--netdev', '--net-address', '10.0.2.15',
            '--lease-watchdog-ms', '1500', '--fastcall', '--no-oracle', '--gpu', SERVER, 'gpu-0', '--gpu-virgl', '--gpu-require-server',
            '--gpu-region-mib', c['guest_mib'] + c['host_mib'], '--gpu-scanout', c['display'], '--gpu-display', SERVER, 'wayland-0']
    for mount in c['mounts']:
        argv += ['--xmount', mount]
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


def main():
    outcome = {'started': time.time()}
    threading.Thread(target=sampler, daemon=True).start()
    try:
        boot(disks())
        wait_for('guest ssh', lambda: guest('true', 15) is not None, 240, 2)
        outcome['ssh_s'] = round(time.time() - outcome['started'], 1)
        if CONFIG['login']:
            login()
            step('desktop at rest', lambda: None, changes=False)
            return
        wait_for('the Plasma session', lambda: guest('pgrep -u 1000 -x plasmashell && pgrep -u 1000 -x kwin_wayland', 20), 240, 2)
        wait_for('a picture', lambda: (shot := picture()) and lit(shot) > 0.2, 120, 2)
        outcome['desktop_s'] = round(time.time() - outcome['started'], 1)
        time.sleep(CONFIG['settle_s'])
        step('desktop at rest', lambda: None, changes=False)
        outcome['memory_before'] = memory()
        big, small = CONFIG['display'], CONFIG['small']
        if CONFIG['contexts']:
            contexts(CONFIG['contexts'])
        else:
            for n in range(1, CONFIG['rounds'] + 1):
                desktop(n, big, small)
        step('close Steam', lambda: guest('steam -shutdown; sleep 8; systemctl --user stop dg-steam.service; pkill -u 1000 steam; true', 60) and None,
             changes=False)
        time.sleep(CONFIG['settle_s'])
        step('desktop at the end', lambda: None, changes=False)
        outcome['memory_after'] = memory()
    except (Dead, KeyboardInterrupt) as error:
        outcome['dead'] = str(error) or 'it took too long'
        save('dead')
        print('DEAD:', error, flush=True)
        # what it looks like a little later: does the queue come back by itself?
        time.sleep(20)
    except Exception as error:
        outcome['broken'] = repr(error)             # the check's own fault: no verdict
        raise
    finally:
        collect()
        outcome['gpu_end'] = gpu_stats()
        stopping.set()
        if sh(['kldstat', '-q', '-m', 'lkl_loader']).returncode == 0:
            outcome['halt'] = halt()
        outcome['alive'] = {name: p.poll() is None for name, p in children.items()}
        # The guest is gone: the compositor takes its session down and leaves by itself.
        (SERVER / 'halted').touch()
        if 'compositor' in children:
            try:
                outcome['compositor_exit'] = children['compositor'].wait(30)
            except subprocess.TimeoutExpired:
                outcome['compositor_exit'] = None
        for name in ('ring', 'compositor'):
            if name in children and children[name].poll() is None:
                os.killpg(children[name].pid, signal.SIGTERM)
        (RUN / 'vm-kernel.txt').write_text(sh(['dmesg']).stdout[-20000:])
        for core in RUN.glob('*.core'):         # the compositor crashed: where, in every thread
            bt = sh(['lldb', '-b', '-c', str(core), '-o', 'bt', '-o', 'thread backtrace all', str(FRONTEND / 'compositor')], timeout=300)
            (RUN / 'compositor-backtrace.txt').write_text(bt.stdout + bt.stderr)
        sh(['gunion', 'destroy', '-f', 'md0-vtbd2.union'])          # so that another session can follow in this VM
        sh(['mdconfig', '-d', '-u', 'md0'])
        (RUN / 'upper.img').unlink(missing_ok=True)
        outcome['seconds'] = round(time.time() - outcome['started'], 1)
        (RUN / 'outcome.json').write_text(json.dumps(outcome, indent=1))
        print('OUTCOME', json.dumps(outcome), flush=True)


children, games, stats, stopping = {}, {}, [], threading.Event()
count, still, last_shot, pointer = 0, 0, None, (0.5, 0.5)
if __name__ == '__main__':
    main()
