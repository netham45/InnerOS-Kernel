#!/usr/bin/env python3
"""Runs in the FreeBSD VM as root, started by check.py: run.py CONFIG RUN. The short run: one evening with the console, packed into minutes.

A session is frozen and killed, and the next one starts over the same core and disk. Steam opens and downloads, Vulkan windows are looked at, a game's
load runs with its window on the television while the desktop is used around it, sound plays, a container runs and a USB stick is read. The game quits, a
bigger program takes everything, the desktop's programs come back, and the session is closed while the disk is busy. Then the disk is compared. The
next session is powered off from Linux's own menu.

rows.json has one entry per rule: passed or not, and what was seen. A rule whose part didn't run is missing there, and check.py calls it "none".
CONFIG["parts"] says which parts run: relaunch, pins, steam, windows, killed, game, desktop, devices, close, poweroff."""
import array
import hashlib
import json
import os
import re
import shlex
import signal
import struct
import subprocess
import sys
import threading
import time
import traceback
from pathlib import Path

import drive
import frames
import game
import proton
from drive import (ALT, CONFIG, CTL, ESC, META, SERVER, SSH, TAB, USER, W, Dead, app, cursor, differs, guest, keys, lit, memory, mode, picture, sh, spawn, step,
                   wait_for, waiting, zoom_in, zoom_out)
from vulkan_windows import PLACE, cube, look, place

TOP, PARTS, BASELINE = drive.RUN, set(CONFIG['parts']), CONFIG['baseline']
TB = drive.TB
rows, lock = {}, threading.Lock()


def row(name, passed, seen, since=None, until=None):
    """`since` and `until`: when it was measured, for the rules whose result depends on how fast this machine is. `passed` None: not run, `seen` says what there was."""
    with lock:
        rows[name] = {'passed': passed if passed is None else bool(passed), 'seen': seen if isinstance(seen, str) else json.dumps(seen), **({'time': [round(since, 2), round(until or time.time(), 2)]} if since else {})}
        (TOP / 'rows.json').write_text(json.dumps(rows, indent=1))
        print(json.dumps({'row': name, **rows[name]}), flush=True)


def beside(name, work):
    """A part that runs beside the others. Whatever goes wrong in it fails its rule, not the run."""
    def body():
        since = time.time()
        try:
            row(name, *work(), since)
        except Exception:
            row(name, False, traceback.format_exc()[-600:])
    thread = threading.Thread(target=body, daemon=True)
    thread.start()
    return thread


def root(command, timeout=60):
    return guest(f"echo {USER} | sudo -S -p '' sh -c {shlex.quote(command)}", timeout)


def over(rule, seen):
    """The numbers of this rule that are worse than game-baseline.json allows. A missing number is worse."""
    return [f'{key} is {seen.get(key)}, at most {most}' for key, most in BASELINE[rule].items() if not isinstance(seen.get(key), (int, float)) or seen[key] > most]


# ---- the picture, all the time ------------------------------------------------------------------------------------------
class Watch(threading.Thread):
    """How long the television is black, looked at four times a second."""

    def __init__(self):
        super().__init__(daemon=True)
        self.black, self.since, self.on = [], None, True
        self.start()

    def run(self):
        while self.on:
            shot, now = picture(), time.monotonic()
            if shot and lit(shot) < 0.02:
                self.since = self.since or now
            else:
                self.black += [now - self.since] if self.since else []
                self.since = None
            time.sleep(0.25)

    def end(self):
        self.on = False
        self.join(30)
        return round(max(self.black + [time.monotonic() - self.since if self.since else 0], default=0), 1)


def answers(action, seconds=20, seen=lambda before, shot: differs(before, shot) > 0.002):
    """How long after `action` the picture changes."""
    before, start = picture(), time.monotonic()
    action()
    while time.monotonic() - start < seconds:
        shot, now = picture(), time.monotonic()
        if shot and before and seen(before, shot):
            return round(now - start, 1)
        time.sleep(0.05)
    return None


def menu(action):
    """How long after `action` the menu is there: it covers the lower left corner above the panel, where nothing else of ours is. Any change will not do:
    the terminal scrolls all the time."""
    def corner(shot):
        w, h, data = shot
        x, wide, rows = w // 100, w // 6, range(h * 6 // 10, h * 9 // 10, 4)
        return wide, len(rows), b''.join(data[(y * w + x) * 3:(y * w + x + wide) * 3] for y in rows)
    return answers(action, seen=lambda before, shot: before[:2] == shot[:2] and differs(corner(before), corner(shot)) > 0.5)


# ---- launching ------------------------------------------------------------------------------------------------------------
def up(disk, load):
    """Until the desktop is there. The clock is asked with the first answer of the guest."""
    drive.stats.clear()
    drive.stopping = threading.Event()
    threading.Thread(target=drive.sampler, daemon=True).start()
    start = time.monotonic()
    drive.boot(disk, load)

    def with_compositor(test):
        if drive.children['compositor'].poll() is not None:
            raise Dead('the compositor ended while Linux started')
        return test()
    wait_for('guest ssh', lambda: with_compositor(lambda: guest('true', 15) is not None), 240, 1)
    asked = time.time()
    guest_time = float(sh([*SSH, 'date +%s.%N'], timeout=20, check=True).stdout)
    whole = lambda: (shot := picture()) and lit(shot) > 0.8
    wait_for('the panel', lambda: with_compositor(lambda: (shot := picture()) and lit(shot) > 0.02 and guest('pgrep -u 1000 -x plasmashell', 15) is not None), 240, 1)
    end = time.monotonic() + 120
    while not (wallpaper := bool(with_compositor(whole))) and time.monotonic() < end:
        time.sleep(1)
    return {'desktop_s': round(time.monotonic() - start, 1), 'clock_off_s': round(max(asked - guest_time, guest_time - time.time(), 0), 2), 'wallpaper': wallpaper}


def freeze():
    """What the user's frozen sessions were like: freed textures stay in use for ever, then the desktop stands still with requests in the queue."""
    (SERVER / 'freeze.pages').touch()
    for command in ('konsole', 'dolphin /usr/share'):
        guest(f'systemd-run --user --quiet --collect --unit=dg-{command.split()[0]} {command}', 20)
        time.sleep(3)
    guest('systemctl --user stop dg-konsole; true', 20)
    (SERVER / 'freeze.queue').touch()
    guest('systemd-run --user --quiet --collect --unit=dg-konsole konsole', 20)

    def stands():
        recent = [r['gpu'] for r in drive.stats[-7:] if r['gpu']]
        return len(recent) == 7 and len({g['sc_frames'] for g in recent}) == 1 and all(waiting(g) > 0 for g in recent)
    wait_for('the frozen desktop', stands, 60)


def stop():
    """The core has to stop and give everything back: beside the compositor with gpud in it, or after both were killed. Returns what isn't right."""
    bad, start, tries = [], time.monotonic(), 0
    while (r := sh([CTL, 'halt'], timeout=300)).returncode and time.monotonic() - start < 60:
        tries += 1
        time.sleep(0.2)
    took = round(time.monotonic() - start, 1)
    if r.returncode or took > 60:
        bad.append(f'HALT: {r.returncode} after {took} s: {(r.stdout + r.stderr).strip()[-200:]}')
    if sh([CTL, 'halt'], timeout=60).returncode:
        bad.append('a second HALT is refused')
    drive.stopping.set()
    time.sleep(1.5)
    (SERVER / 'halted').touch()
    ring = (drive.RUN / 'core-ring.log').read_text(errors='replace')
    if refused := re.findall(r'[^\n]*gpu-guest-pages[^\n]*', ring):
        bad.append(f'pages the GPU server kept: {refused[-1][:200]}')
    if (leak := re.findall(r'core: LEAK total=(\d+)', ring)) != ['0']:
        bad.append(f'the core still has memory, or did not say: LEAK total={leak}')
    return bad, took


def kill():
    process = drive.children['compositor']
    if process.poll() is None:
        os.killpg(process.pid, signal.SIGKILL)
    process.wait(30)
    drive.children['pulse'].terminate()                 # a new session has its own
    if 'pads' in drive.children:
        drive.children['pads'].terminate()              # until it's gone the module is in use
        drive.children['pads'].wait(20)


def end_module(what):
    r = sh([CTL, 'reset'], timeout=120) if what == 'reset' else None
    drive.children['ring'].terminate()                  # it holds the device open
    drive.children['ring'].wait(20)
    r = r or sh(['kldunload', 'lkl_loader'], timeout=120)
    return [f'{what}: {(r.stdout + r.stderr).strip()[-200:]}'] if r.returncode else []


def killed_session(disk):
    drive.RUN = TOP / 'launch-1'
    drive.RUN.mkdir()
    try:
        seen = up(disk, True)
        # What KWin draws only now and then, once: the software driver compiles its shaders for up to 20 s and shows nothing meanwhile, which beside the
        # game would count as the game's late frames. The next session has them from the cache, as the console does.
        for act in (mode(CONFIG['small']), zoom_in, zoom_out, mode(CONFIG['display']), lambda: keys(META, W), lambda: keys(ESC)):
            act()
            time.sleep(1.5)
        wait_for('the compiled shaders', lambda: len(drive.stats) > 4 and all(r['gpu'] and waiting(r['gpu']) == 0 for r in drive.stats[-4:]), 90)
        freeze()
        kill()
        bad, seen['halt_s'] = stop()
        bad += end_module('reset')
    except Dead as error:
        drive.save('dead')
        drive.collect()
        row('launch_again', False, f'the first session: {error}; see launch-1')
        raise
    finally:
        drive.RUN = TOP
    if bad:
        row('launch_again', False, '; '.join(bad))
        raise Dead('the core did not stop')
    return seen


# ---- pinned programs ----------------------------------------------------------------------------------------------------------
def pin(mode, app, tag, seen='0'):
    """One call of the launcher's helper, as its manager makes it: root, outside of the login. Its exit code."""
    call = shlex.join(['/bin/sh', '-c', CONFIG['pin_helper'], 'inneros-pin', mode, 'desktop', app, 'Pinned by the check', tag, seen])
    out = guest(f"echo {USER} | sudo -S -p '' {call}; echo $?", 120)
    return int(out.split()[-1]) if out else None


def pin_start(app, tag):
    end, seen = time.monotonic() + 300, '0'
    while (rc := pin('wait', app, tag)) == 10 and time.monotonic() < end:
        pass
    while rc in (0, 10) and (rc := pin('start', app, tag, seen)) == 10 and time.monotonic() < end:
        seen = '1'
    return rc


def pins():
    """The desktop has just started Steam by itself, and Steam updates itself and starts again: the shortcut of a Steam game gives its address to the Steam that
    stays. Nobody is logged in here, so no game starts. What Steam writes when it carries out an address is written in its place, and the helper sees it."""
    guest('mkdir -p .local/share/applications && printf "[Desktop Entry]\\nType=Application\\nName=Pinned\\nExec=steam steam://rungameid/480\\n" > .local/share/applications/dg-pinned.desktop')
    said = {}
    first = pin_start('dg-pinned.desktop', 'aaaaaaaaaaaaaaaa')
    # when the address was given, and whether the Steam that runs now, the one that opened the log, was there already or has it in its command
    said['given'] = (guest('''log=.local/share/Steam/logs/console_log.txt; for i in $(seq 90); do grep -q "$(date +%F).*login window painted" $log && break; sleep 1; done; sleep 5
        opened=$(date -d "$(grep "Console Log Start" $log | tail -1 | cut -c2-20)" +%s); given=$(journalctl --user -b -o short-unix --no-pager | grep "Started .* - Pinned by the check" | tail -1 | cut -d. -f1)
        tr "\\0" " " < /proc/$(cat .steam/steam.pid)/cmdline | grep -q rungameid/480 && echo command || echo $((given - opened))''', 130) or 'no answer').strip()
    reached = said['given'] == 'command' or re.fullmatch(r'\d+', said['given']) is not None
    written = threading.Timer(8, guest, ("echo '[now] ExecuteSteamURL: \"steam://rungameid/480\"' >> .local/share/Steam/logs/console_log.txt",))
    written.start()
    said['codes'] = [first, pin_start('dg-pinned.desktop', 'bbbbbbbbbbbbbbbb')]
    written.join()
    said['program'] = [pin_start('org.kde.dolphin.desktop', 'cccccccccccccccc'), pin('watch', 'org.kde.dolphin.desktop', 'cccccccccccccccc')]
    guest('systemctl --user stop app-org.kde.dolphin@cccccccccccccccc.service; true')
    return reached and said['codes'] == [6, 0] and said['program'] == [0, 10], said


# ---- Steam ----------------------------------------------------------------------------------------------------------------
def steam_opens():
    """Steam installs its update at every login here, because the installed disk stays as it is, and then starts itself again. It gives its update window 250 ms
    to go (steam_window.py), and the window goes when its last frame is shown. On a desktop at rest that takes 20 ms, but seconds while the software driver
    compiles a shader or draws the whole desktop anew; the console has a GPU for that. So nothing else is opened until Steam is there.
    Returns how long the update window needs to go."""
    with open(TB / 'testbed/desktop/vm/steam_window.py', 'rb') as f:
        out = sh([*SSH, drive.ENV + 'python3 -'], stdin=f, timeout=120)
    end = time.monotonic() + 240
    while time.monotonic() < end and guest('pgrep -x steamwebhelper', 20) is None:
        time.sleep(1)
    try:
        return sorted(json.loads(out.stdout))[1]
    except ValueError:
        return (out.stdout + out.stderr).strip()[-200:] or 'no answer'


# ---- beside the game ------------------------------------------------------------------------------------------------------
def steam_downloads():
    """Steam's own downloader takes a free server program while everything else happens."""
    guest("mkdir -p sc && cd sc && curl -fsSL https://steamcdn-a.akamaihd.net/client/installer/steamcmd_linux.tar.gz | tar xz && systemd-run --user --quiet "
          "--collect --unit=dg-download --working-directory=$HOME/sc sh -c 'for i in 1 2 3; do ./steamcmd.sh +force_install_dir $HOME/sc/app +login anonymous +app_update 896660 +quit > log 2>&1; grep -q Success log && break; done'", 120)


def steam_state(closes):
    """Steam's window is there, its downloader took 200 MiB in the time of this run, or in the minute after the rest, and its update window went in time."""
    end = time.monotonic() + 60
    while time.monotonic() < end and guest('test "$(du -sm sc/app | cut -f1)" -ge 200', 30) is None:
        time.sleep(3)
    out = guest('echo "mib $(du -sm sc/app 2>/dev/null | cut -f1)"; echo "window $(pgrep -x steamwebhelper | wc -l)"; grep -a "ERROR!" sc/log | head -3; tail -n 1 sc/log', 60) or 'no answer'
    mib, window = (int((re.search(rf'^{key} (\d+)', out, re.M) or [0, 0])[1]) for key in ('mib', 'window'))
    return (mib >= 200 and window > 0 and 'ERROR!' not in out and isinstance(closes, int) and closes <= 250,
            f'{mib} MiB downloaded, {window} processes of the Steam window, its update window goes after {closes} ms; {" ".join(out.splitlines()[2:])[:200]}')


def game_gpu():
    """The device a game takes (gpu_pick.c): on the desktop and in Steam's container, whose first start unpacks it."""
    wait_for("Steam's container", lambda: guest('test -x .local/share/Steam/steamrt64/pv-run.sh && pgrep -x steamwebhelper', 20), 420, 3)
    seen, good = {}, True
    for where, command in (('the desktop', './game/gpu_pick'), ("Steam's container", f'{game.CONTAINER}./game/gpu_pick')):
        out = (guest(f'timeout 300 {command} 2>/dev/null; echo "exit $?"', 330) or 'no answer').strip()
        good = good and out.endswith('exit 0')
        seen[where] = (game.rows(out) or [{}])[-1].get('takes') or out[-200:]
    return good, seen


def container():
    start = time.monotonic()
    out = guest("podman run --rm docker.io/library/alpine sh -c 'wget -qO- http://example.com | grep -c Example; echo $((6 * 7))' 2>&1; true", 240) or 'no answer'
    return out.split()[-1:] == ['42'] and out.split()[-2:-1] not in ([], ['0']), f'{round(time.monotonic() - start)} s: {out.strip()[-200:]}'


def sound():
    """20 s of a tone from a program in the guest, recorded where the television's loudspeaker would be: no gap in it. The user's systemd starts the player, as
    the desktop starts its programs: each in a memory group of its own, not in the one of everything this check starts over ssh. It has no real-time priority.
    pw-cat reads a file at the moment it is due. Music players read seconds ahead, as this does through a pipe of 1 MiB, 5 s."""
    make = ("import fcntl,math,struct,sys; fcntl.fcntl(1,fcntl.F_SETPIPE_SZ,1<<20); "
            "one=b''.join(struct.pack('<hh',*(int(12000*math.sin(2*math.pi*440*i/48000)),)*2) for i in range(4800)); sys.stdout.buffer.write(one*200)")
    play = f'python3 -c {shlex.quote(make)} | pw-cat -p --raw --format s16 --rate 48000 --channels 2 -'
    server = f'unix:{SERVER}/pulse'
    with open(drive.RUN / 'tone.raw', 'wb') as out:
        # The null sink renders 2 s of silence at once when no stream wants less, and hands them to a recorder even if a stream comes back a moment later: 2 s that were never on
        # the air.  No loudspeaker reads that far ahead, and with a recorder that wants 100 ms this one does not either.
        recorder = subprocess.Popen(['rtprio', '6', 'parec', '-s', server, '-d', 'tv.monitor', '--latency-msec=100', '--raw', '--format=s16le', '--rate=48000', '--channels=1'], stdout=out)
        played = guest(f'systemd-run --user --quiet --wait --collect -p RuntimeMaxSec=60 bash -o pipefail -c {shlex.quote(play)} && echo played', 90)
        time.sleep(1)
        recorder.terminate()
        recorder.wait(10)
    heard = (drive.RUN / 'tone.raw').read_bytes()
    samples = array.array('h', heard[:len(heard) & ~1])
    peaks = [max(samples[at:at + 240:7], default=0) for at in range(0, len(samples), 240)]              # 5 ms each, more than two waves
    loud = [peak > max(peaks) / 4 and peak > 100 for peak in peaks]                                    # how loud it is depends on the desktop's volume
    if not played or True not in loud:
        return False, f'nothing was heard; the player: {(played or "failed").strip()}'
    first, last = loud.index(True), len(loud) - 1 - loud[::-1].index(True)
    gaps, silent = [], 0                                    # (after so many seconds, ms)
    for n, heard in enumerate(loud[first:last + 1]):
        if heard and silent > 2:
            gaps.append((round((n - silent) * 0.005, 1), silent * 5))
        silent = 0 if heard else silent + 1
    seconds = (last - first) * 0.005
    if not gaps:
        (drive.RUN / 'tone.raw').unlink()
    return seconds > 19.5 and not gaps, f'{seconds:.1f} s of 20 heard' + (f', silent (after s, for ms): {gaps[:12]}' if gaps else '')


def usb_stick():
    """The stick goes from FreeBSD through usbipd to the guest; it is read whole and compared, and 16 MiB are written and read back."""
    usbipd = TB / CONFIG['usbipd']
    sys.path.insert(0, str(usbipd))
    from usbip import Controller, rule
    spawn('usbipd', [usbipd / 'usbipd'], 'usbipd.log')
    for _ in range(50):                                     # its first connection is its controller, and it ends with it
        try:
            control = Controller(9643)
            break
        except OSError:
            time.sleep(0.2)
    control.rules(rule({'vid': '46f4', 'pid': '0001'}))
    start = time.monotonic()
    wait_for('the stick in the guest', lambda: guest('test -b /dev/disk/by-id/usb-*INNEROS-STICK*0', 15) is not None, 60, 1)
    attached = round(time.monotonic() - start, 1)
    out = root('D=$(ls /dev/disk/by-id/usb-*INNEROS-STICK*0); dd if=$D bs=1M iflag=direct 2>/dev/null | sha256sum; head -c 16M /dev/urandom > /tmp/s; '
               'dd if=/tmp/s of=$D bs=1M oflag=direct conv=fsync 2>/dev/null; dd if=$D bs=1M count=16 iflag=direct 2>/dev/null | cmp - /tmp/s && echo same', 240) or 'no answer'
    drive.usb = control                                     # the server ends when this connection closes
    return CONFIG['stick_sha256'] in out and out.strip().endswith('same'), f'attached after {attached} s, 64 MiB read, 16 MiB written: {out.strip()[-90:]}'


PAD_GUEST = '''
import fcntl, glob, os, struct, time
def pads():
    try: return [f"/dev/input/{p.split('/')[4]}" for p in glob.glob("/sys/class/input/event*/device/name") if "DualSense" in open(p).read()]
    except OSError: return pads()       # it went away in between
def until(what, seconds):
    end = time.monotonic() + seconds
    while time.monotonic() < end:
        if what(): return True
        time.sleep(0.05)
    raise SystemExit("not within %d s" % seconds)
until(pads, 20)
print("plugged in", flush=True)
fd, seen = os.open(pads()[0], os.O_RDWR | os.O_NONBLOCK), set()
def read():
    try: data = os.read(fd, 24 * 64)
    except BlockingIOError: return False
    for at in range(0, len(data), 24):
        kind, code, value = struct.unpack_from("<HHi", data, at + 16)
        if (kind, code) == (1, 0x130): seen.add("button %d" % value)
        if (kind, code) == (3, 0) and (value > 200 or value < 50): seen.add("stick")
    return {"button 0", "button 1", "stick"} <= seen
until(read, 15)
print("input", flush=True)
effect = bytearray(struct.pack("<HhHHHHH2xHH28x", 0x50, -1, 0, 0, 0, 5000, 0, 0xc000, 0x4000))      # both motors, unequal
fcntl.ioctl(fd, 0x40304580, effect)
number = struct.unpack_from("<h", effect, 2)[0]
os.write(fd, struct.pack("<qqHHi", 0, 0, 0x15, number, 1))
time.sleep(1.5)
os.write(fd, struct.pack("<qqHHi", 0, 0, 0x15, number, 0))
print("motors", flush=True)
until(lambda: not pads(), 20)
print("unplugged", flush=True)
'''


def controller():
    """A DualSense is plugged in: the guest gets its button and stick, its motors turn as a guest program says and stop again, and it goes when it is unplugged."""
    if not CONFIG['pads']:
        return False, 'this core has no `lklctl boot --pad-input`'
    motors, start = [], time.monotonic()
    done = threading.Event()

    def pad(connected, pressed=False):
        with open(SERVER / 'pad', 'r+b', buffering=0) as f:
            f.write(struct.pack('<I6BB', 0x4000 if pressed else 0, 255 if pressed else 128, 128, 128, 128, 0, 0, connected))
            f.seek(11)
            return tuple(f.read(2))

    def play():
        n = 0
        while not done.is_set():
            now = pad(True, n % 20 < 10)
            n += 1
            if now != (motors[-1] if motors else (0, 0)):
                motors.append(now)
            if len(motors) > 1 and motors[-1] == (0, 0):
                break
            time.sleep(0.02)
        pad(False)
    hand = threading.Thread(target=play)
    hand.start()
    out = root(f'python3 -c {shlex.quote(PAD_GUEST)} 2>&1; true', 90) or 'no answer'
    done.set()
    hand.join()
    good = out.split('\n')[:4] == ['plugged in', 'input', 'motors', 'unplugged'] and motors == [(0xc0, 0x40), (0, 0)]
    return good, f'{", ".join(out.split(chr(10)))[-300:]}; the motors: {motors}; {time.monotonic() - start:.0f} s'


# ---- windows, game, desktop --------------------------------------------------------------------------------------------------
# In the guest, as root: whole screen buffers in one piece, [in the areas set aside at boot, in the places of games].  Their pages are the only ones in use that are
# neither cache, nor a program's, nor part of a compound page (virtgpu_contig.c): OTHER are the bits that say so (include/uapi/linux/kernel-page-flags.h).
PIECES = '''import array, re, sys
OTHER = sum(1 << bit for bit in (5, 7, 10, 12, 14, 15, 16, 20, 26, 32))
size = int(sys.argv[1])
zone = re.split(r"zone +Movable", open("/proc/zoneinfo").read())[1]
start, pages = int(re.search(r"start_pfn: +(\\d+)", zone)[1]), int(re.search(r"spanned +(\\d+)", zone)[1])
start, end = -(-start // 512) * 512, start + pages
flags = open("/proc/kpageflags", "rb", 0)
found, run, at = [0, 0], 0, start
while at + 512 <= end:
    flags.seek(at * 8)
    pages = array.array("Q", flags.read(4096))
    whole = len(pages) == 512 and not any(p & OTHER for p in pages)
    at += 512
    run = run + 1 if whole else 0
    if run * 512 == size:
        found[at - size >= start + 11 * size] += 1
        run = 0
print(*found)
'''


def pieces():
    """What PIECES counts, or [0, 0] and what it said instead."""
    width, height = (int(n) for n in CONFIG['display'].split('x'))
    size = -(-(-(-width // 128) * -(-height // 128) * 65536) // (2 << 20)) * 512
    out = root(f'python3 -c {shlex.quote(PIECES)} {size}', 60) or 'no answer'
    return ([int(n) for n in out.split()], '') if re.fullmatch(r'\d+ \d+\s*', out) else ([0, 0], f' ({out[-200:]})')


def way_to_display(before=None, after=0):
    """Whether the fullscreen game's pictures go to the display themselves within 15 s, and go on doing so for 3 s: the compositor's log has a line
    for every change, composited and why, and none for a game whose first picture already goes there itself after a desktop whose pictures did.
    `before`: how many images in one piece there were before the game, for one so small that its own may lie in the areas. `after`: how long the log was then:
    the desktop's own pictures go to the display themselves, too, so without a line since then the game's images must be there as well."""
    end, since, way = time.monotonic() + 15, None, 'unknown'
    while time.monotonic() < end:
        log = (drive.RUN / 'gpud.log').read_bytes()
        changed = re.findall(rb'scanout path=([^\n]*) commit=(\d+)', log[after:])[-1:]
        way, commit = (x.decode() for x in (changed or re.findall(rb'scanout path=([^\n]*) commit=(\d+)', log)[-1:] or [(b'unknown', b'')])[0])
        if way != 'direct':
            since = None
        elif not since or since[0] != commit:
            since = commit, time.monotonic()
        elif time.monotonic() - since[1] >= 3:
            # the test bed maps a scattered image as one, too: the guest says whether it really is one
            (areas, places), wrong = pieces()
            own = places if before is None else areas + places - before
            if own < 3 and not changed and before is not None:
                time.sleep(1)
                continue
            return own >= 3, f'direct; screen images in one piece: {places} of games, {areas} in the areas' + ('' if before is None else f', {before} before it') + wrong
        time.sleep(0.2)
    return False, f'{way}, or not for 3 s'


def windows():
    """vkcube as X11 and Wayland program, windowed and fullscreen."""
    good, seen = True, {}
    for kind, wsi in (('Wayland', 'wayland'), ('X11', 'xcb')):
        cube(wsi)
        for full in (False, True):
            place(full)
            passed, found = look(full, 20)
            drive.save(f'vulkan-{wsi}-{"full" if full else "window"}')
            good, seen[f'{kind} {"fullscreen" if full else "window"}'] = good and passed, found
        log = guest('journalctl --user -u dg-cube -n 20 --no-pager -o cat; systemctl --user stop dg-cube', 40) or ''
        if 'Selected GPU 0: Virtio-GPU Venus' not in log:
            good, seen[kind] = False, f'not on Venus: {log.strip()[-200:]}'
    return good, seen


def quiet(seconds=180):
    """Waits until the desktop has finished starting: no more than 5 pictures a second for 5 s. Until then it draws up to 90, and a program's frames are fewer."""
    end, still, last = time.monotonic() + seconds, 0, None
    while still < 5 and time.monotonic() < end:
        now = (drive.gpu_stats() or {}).get('sc_frames')
        still = still + 1 if None not in (now, last) and now - last <= 5 else 0
        last = now
        time.sleep(1)


def killed_waiting():
    """gpu_killed: a program is killed while its GPU work waits for a signal only it could give. Its memory and its context are gone within a second, and
    another program's work goes on."""
    program = subprocess.Popen([*SSH, 'cd game && timeout 120 ./gpu_killed 1024; echo "exit $?"'], stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, text=True)
    live = lambda: (drive.gpu_stats() or {'ctx_live': float('nan')})['ctx_live']
    seen, contexts, held = [], [], 0
    for line in program.stdout:
        if '"waits"' in line:
            held = live()
        elif '"kill"' in line:
            start = time.monotonic()
            while not (gone := live()) < held and time.monotonic() - start < 5:
                time.sleep(0.02)
            contexts.append(round(time.monotonic() - start, 2) if gone < held else 'never')
        seen.append(line.strip())
    passed = seen[-1:] == ['exit 0'] and len(contexts) == 3 and all(s != 'never' and s <= 1 for s in contexts)
    if not passed:
        drive.look_inside(60)                               # what still holds it is in lldb.log
    return passed, f'the context was gone after {contexts} s; ' + ' '.join(s for s in seen if '"kill"' not in s)


class Game:
    """game_load play: it reports every level and shows a picture all the time."""

    def __init__(self):
        want = game.wanted()
        self.began = self.loaded = time.time()
        guest('rm -f game/play.jsonl; systemd-run --user --quiet --collect --unit=dg-game --working-directory=$HOME/game -E WAYLAND_DISPLAY -E DISPLAY -E XAUTHORITY '
              f'sh -c "./game_load play $HOME/game-files {want["gpu"]} {want["own"]} {want["read"]} {game.LEVELS} {game.BUFFERS} > play.jsonl; echo exit \\$? >> play.jsonl"')
        self.own, self.want = want['own'], want['gpu']

    def said(self):
        return guest('cat game/play.jsonl', 30) or ''

    def wait_level(self, n, seconds):
        end = time.monotonic() + seconds
        while time.monotonic() < end:
            out = self.said()
            if f'"level": {n},' in out or 'exit ' in out or '"error"' in out:
                self.loaded = time.time() if n == 0 else self.loaded
                return
            time.sleep(1)

    def judge(self, ended):
        """After its end: the first level, then all the others."""
        out = self.said()
        (TOP / 'play.jsonl').write_text(out)
        levels, end = [r for r in game.rows(out) if 'level' in r], next((r for r in game.rows(out) if 'end' in r), {})
        done = out.strip().endswith('exit 0') and len(levels) == game.LEVELS
        if not levels:
            for name in ('game_level', 'game_changes'):
                row(name, False, f'no level was loaded: {out.strip()[-300:]}')
            return
        first, rest = levels[0], levels[1:] or [{}]
        bad = over('game_level', first)
        if self.want >= 4900 and first['told_mib'] < 4900:                    # what the console's game took at least
            bad.append(f'the game was told {first["told_mib"]} MiB of graphics memory: too little for it')
        row('game_level', done and not bad, {'too much': bad, **first}, self.began, self.loaded)
        seen = {'levels': len(levels), 'seconds': round(sum(r.get('seconds', 1e9) for r in rest) / len(rest), 2), 'slowest_buffer_ms': max((r.get('slowest_buffer_ms', 1e9) for r in rest)),
                'read_again_percent': max(r.get('read_again_percent', 1e9) for r in rest), 'pswpin': sum(r.get('pswpin', 0) for r in rest), 'pswpout': sum(r.get('pswpout', 0) for r in rest),
                **{k: end.get(k) for k in ('frames', 'late_frames', 'worst_frame_ms', 'freeze_ms', 'wrong', 'refused')}}
        bad = over('game_changes', seen)                    # late frames: check.py, which knows when the software driver was compiling
        row('game_changes', done and not bad, {'too much': bad, **seen}, self.loaded, ended)


def refresh(hz):
    """Sets the mode of the current size with the wanted refresh rate, as the settings page does."""
    outputs = json.loads(guest('kscreen-doctor -j', 30) or '{"outputs": []}')['outputs']
    output = next((o for o in outputs if o.get('connected')), None)
    if not output:
        return 'NOT STARTED: no display'
    now = next(m for m in output['modes'] if m['id'] == output['currentModeId'])
    found = next((m for m in output['modes'] if m['size'] == now['size'] and abs(m['refreshRate'] - hz) < 1), None)
    if not found:
        return f'no mode with {hz} Hz: {sorted({round(m["refreshRate"], 2) for m in output["modes"]})}'
    guest(f'kscreen-doctor output.{output["name"]}.mode.{found["id"]}', 60)
    return f'{hz} Hz'


def desktop():
    """Around the running game, in a window of its own."""
    big, small = CONFIG['display'], CONFIG['small']
    watch, slow = Watch(), []
    step('cursor', cursor, changes=False)
    opens = menu(lambda: drive.click(0.0085, 0.977))        # the menu's button in the corner: only a pointer that points right opens it
    drive.save('menu')
    keys(ESC)
    step(f'resolution {small}', mode(small), settle=3)
    step('zoom in', zoom_in)
    step('zoom out', zoom_out)
    step(f'resolution {big}', mode(big), settle=3)
    fast = step('120 Hz', lambda: refresh(120), changes=False, settle=3)
    step('cursor at 120 Hz', cursor, changes=False)
    step('60 Hz', lambda: refresh(60), changes=False, settle=2)
    step('overview', lambda: keys(META, W), settle=1.5)
    step('close the overview', lambda: keys(ESC))
    black = watch.end()
    row('desktop', black <= 1 and opens is not None, f'black for at most {black} s; the menu opens {opens} s after the click' if opens else 'the click did not open the menu')
    row('refresh_120', fast == '120 Hz', str(fast))


def after_game(play, before):
    """The game quits: its memory is there within a second, a bigger program gets all of it, and the desktop's programs come back."""
    start, quit_at = time.monotonic(), time.time()
    guest('pkill -TERM -x game_load; while pgrep -x game_load >/dev/null; do sleep 0.05; done; true', 60)
    ended = time.monotonic()
    lost = before
    while time.monotonic() - ended < 1.0:
        lost = (before - memory().get('MemAvailable', 0)) >> 10
        if lost < 128:
            break
    row('memory_back', lost < 128, f'{lost} MiB missing 1 s after the game ended (it took {ended - start:.1f} s to quit)', quit_at)
    play.judge(quit_at)

    holder, since = {}, time.time()
    thread = threading.Thread(target=lambda: holder.update(out=guest(f'cd game && timeout 200 ./game_load big 0 {play.own} 15; echo "exit $?"', 230) or 'no answer'))
    thread.start()
    time.sleep(12)
    pressed = time.time()
    smooth = menu(lambda: keys(META))                       # KWin and the panel go on while everything is taken
    drive.save('menu-beside')
    keys(ESC)
    thread.join()
    out = holder['out'].strip()
    seen = (game.rows(out) or [{}])[-1]
    bad = over('game_memory', seen) + ([] if smooth is not None and smooth <= 2 else [f'the menu opened after {smooth} s'])
    row('game_memory', out.endswith('exit 0') and not bad, {'too much': bad, 'menu_s': smooth, 'menu_at': round(pressed, 1), **seen} if seen else out[-300:], since)
    since = time.time()
    back = [answers(lambda: keys(ALT, TAB)) for _ in range(2)]
    row('programs_back', None not in back and max(back) <= 2, f'switching to them took {back} s', since)


# ---- closing ------------------------------------------------------------------------------------------------------------------
BUSY = '''import hashlib, os
d = os.path.expanduser("~/busy"); os.makedirs(d, exist_ok=True); at = os.open(d, os.O_RDONLY); n = 0
while True:
    data = os.urandom(4 << 20); f = os.open(f"{d}/{n:04d}", os.O_CREAT | os.O_WRONLY); os.write(f, data); os.fsync(f); os.close(f); os.fsync(at)
    print(n, hashlib.sha256(data).hexdigest(), flush=True); n += 1
'''


def close_busy(disk):
    """The session ends while files are written. Every file a program was told is on the disk must be there afterwards, and the file system must be clean."""
    writer = subprocess.Popen([*SSH, f'dd if=/dev/zero of=$HOME/noise bs=1M count=4000 2>/dev/null & exec python3 -c {shlex.quote(BUSY)}'], stdout=subprocess.PIPE,
                              stderr=subprocess.DEVNULL, text=True)
    written = []
    threading.Thread(target=lambda: written.extend(line.split() for line in writer.stdout), daemon=True).start()
    time.sleep(8)
    frozen = sh([CTL, 'storage', 'freeze'], timeout=60)     # the console warns the compositor before it kills it, and the compositor asks for the same
    kill()
    bad, took = stop()
    writer.kill()
    bad += [f'freezing the disks: {(frozen.stdout + frozen.stderr).strip()[-200:]}'] if frozen.returncode else []
    bad += end_module('unload')
    files = [w for w in list(written) if len(w) == 2 and len(w[1]) == 64]
    copies = TOP / 'busy'
    copies.mkdir()
    (TOP / 'debugfs.txt').write_text(''.join(f'dump "{CONFIG["home_on_disk"]}/busy/{int(n):04d}" {copies}/{n}\n' for n, _ in files))
    sh(['debugfs', '-f', str(TOP / 'debugfs.txt'), disk[0]], timeout=300)
    wrong = [n for n, digest in files if not (copies / n).exists() or hashlib.sha256((copies / n).read_bytes()).hexdigest() != digest]
    sh(['rm', '-rf', str(copies)])
    # files that were deleted while a program had them open are still listed: the next mount, and this, lets go of them
    sh(['e2fsck', '-p', disk[0]], timeout=600)
    check = sh(['e2fsck', '-fn', disk[0]], timeout=600)
    if wrong:
        bad.append(f'{len(wrong)} of {len(files)} saved files are missing or different: {wrong[:5]}')
    if check.returncode:
        bad.append(f'the file system is not clean: {check.stdout.strip()[-300:]}')
    row('close', files and not bad, '; '.join(bad) or f'{len(files)} saved files are the same, file system clean, stopped in {took} s')


def power_off():
    """Linux is powered off with the desktop's own command, as its menu does. The compositor with gpud in it goes on until the core has stopped, as on the console."""
    guest('busctl --user call org.kde.Shutdown /Shutdown org.kde.Shutdown logoutAndShutdown', 20)
    start = time.monotonic()
    wait_for('the power-off', lambda: re.search(r'"proc_pid1_exits":[1-9]', sh([CTL, 'snapshot', 'core'], timeout=60).stdout), 120, 0.1)
    off = round(time.monotonic() - start, 1)
    alive = drive.children['compositor'].poll() is None
    bad, took = stop()
    try:
        drive.children['compositor'].wait(30)
    except subprocess.TimeoutExpired:
        bad.append('the compositor did not end')
    kill()
    bad += end_module('unload')
    row('power_off', alive and not bad, '; '.join(bad) or f'Linux was off after {off} s, everything stopped in {took} s' + ('' if alive else ', but the compositor was gone before'))


# the compositor's heap when it crashed; last, for lldb stops at the first name an older version doesn't have (common/bigheap, gpu-server/core/gpud_guest.c, compositor's alloc_site.c)
HEAP = ('arena_present', 'arena_busy', 'arena_used', 'arena_wanted', 'arena_demand', 'mapped_bytes', 'arena_given_at', *(f'heaps[{n}].st_{what}' for n in range(3) for what in ('mapped', 'live')),
        'slabs[0].span_bytes', 'slabs[1].span_bytes')


# ---- the run --------------------------------------------------------------------------------------------------------------------
def main():
    outcome = {'started': time.time()}
    clean = lambda: (TOP / 'outcome.json').write_text(json.dumps(outcome, indent=1))
    disk, open_session = drive.disks(), False
    (TOP / 'shots').mkdir(exist_ok=True)
    try:
        killed = killed_session(disk) if 'relaunch' in PARTS else None
        open_session = True
        try:
            seen = up(disk, 'relaunch' not in PARTS)
        except Dead as error:
            if killed:
                row('launch_again', False, f'the session after the killed one: {error}')
            raise
        clocks = [s['clock_off_s'] for s in (killed, seen) if s]
        if killed:
            row('launch_again', True, {'first': killed, 'second': seen})
        row('clock', max(clocks) <= 1, f'{clocks} s off when the guest first answered')
        row('wallpaper', all(s['wallpaper'] for s in (killed, seen) if s), 'on the picture' if seen['wallpaper'] else 'most of the desktop is still black after 2 minutes')
        outcome['ssh_s'] = seen['desktop_s']
        step('desktop at rest', lambda: None, changes=False)
        others = []
        for tool in ('gpu_pick', 'gpu_killed', 'game_load', 'shader_rebuild'):
            with open(f'/root/{tool}', 'rb') as f:
                subprocess.run([*SSH, f'mkdir -p game game-files && cat > game/{tool} && chmod +x game/{tool}'], stdin=f, timeout=60, check=True)
        root('mount -o ro /dev/vdc /home/bazzite/game-files')
        if 'pins' in PARTS:
            row('pins', *pins())
        if 'steam' in PARTS:
            step('start Steam', app('steam', 'steam'), changes=False)
            closes = steam_opens()
            threading.Thread(target=steam_downloads, daemon=True).start()
            others.append(beside('game_gpu', game_gpu))
        if 'windows' in PARTS:
            row('vulkan_windows', *windows())
        if 'killed' in PARTS:
            if 'steam' not in PARTS:
                quiet()
            since = time.time()
            row('killed_program', *killed_waiting(), since)
        if 'frames' in PARTS:
            (TOP / 'frames.json').write_text(json.dumps(frames.run(CONFIG['small'], CONFIG['display'], refresh)))
        if 'proton' in PARTS:
            since = time.time()
            for rule, (passed, seen) in proton.start(root, pieces, way_to_display).items():
                row(rule, passed, seen, since)
            # last: a compositor that ends here must not take the others' verdicts with it
            since = time.time()
            out = (guest('cd game && { while sleep 1; do date +%s; cat /proc/meminfo; done > meminfo.txt & }; timeout 150 ./shader_rebuild ' + str(CONFIG['guest_mib'] * 2400 // 10240) +
                         '; echo "exit $?"; kill %1', 170) or 'no answer').strip()
            (TOP / 'meminfo-rebuild.txt').write_text(guest('cat game/meminfo.txt', 20) or 'no answer')
            row('shader_rebuild', out.endswith('exit 0'), out, since)
            if not out.endswith('exit 0') and 'ps5wl FATAL' in (TOP / 'gpud.log').read_text(errors='replace'):
                raise Dead('the compositor ended while shaders were built')
        step('open Konsole', app('konsole', "konsole -e bash -c 'while :; do date +%T.%N; ls -la --color /usr/bin | head -40; sleep 0.3; done'"), settle=2)
        step('open Dolphin', app('dolphin', 'dolphin /usr/share'), settle=2)
        if 'game' in PARTS:
            before = memory()['MemAvailable']
            play = Game()
            wait_for('the game', lambda: guest('pgrep -x game_load', 20), 30, 1)
            time.sleep(5)
            if 'devices' in PARTS:
                others += [beside('container', container), beside('usb', usb_stick), beside('sound', sound), beside('controller', controller)]
            moved = [time.time()]
            window = game.look(False)
            moved.append(time.time())
            play.wait_level(0, 60)                          # a game goes fullscreen before or after a level, not while it loads one
            full = game.look(True)
            row('game_window', window['passed'] and full['passed'], {'window': window['said'], 'fullscreen': full['said'], 'placed_at': [round(t, 1) for t in moved]})
            row('no_copy', *way_to_display())
            game.show(False)
            time.sleep(1)
        if 'desktop' in PARTS:
            desktop()
        if 'game' in PARTS:
            play.wait_level(game.LEVELS - 1, 240)
            for other in others:
                other.join(300)
            after_game(play, before)
        for other in others:
            other.join(300)
        if 'steam' in PARTS:
            row('steam', *steam_state(closes))
        step('desktop at the end', lambda: None, changes=False)
    except (Dead, KeyboardInterrupt) as error:
        outcome['dead'] = str(error) or 'it took too long'
        drive.save('dead')
        print('DEAD:', error, flush=True)
    except BaseException:
        outcome['broken'] = traceback.format_exc()[-1500:]
        raise
    finally:
        clean()
        try:
            if open_session and 'compositor' in drive.children:
                drive.collect()
                outcome['gpu_end'], outcome['compositor_alive'] = drive.gpu_stats(), drive.children['compositor'].poll() is None
                if 'close' in PARTS and not outcome.get('dead'):
                    close_busy(disk)
                    open_session = False
                if 'poweroff' in PARTS and not outcome.get('dead'):
                    if not open_session:
                        drive.RUN = TOP / 'power-off'
                        drive.RUN.mkdir()
                        up(disk, True)
                    power_off()
        except Dead as error:
            row('power_off', False, str(error))
        finally:
            drive.stopping.set()
            for child in drive.children.values():
                if child.poll() is None:
                    os.killpg(child.pid, signal.SIGKILL)
            sh([CTL, 'halt'], timeout=300)
            sh(['kldunload', 'lkl_loader'], timeout=120)
            for core in TOP.glob('**/*.core'):              # the compositor crashed: where, in every thread
                bt = sh(['lldb', '-b', '-c', str(core), '-o', 'bt', '-o', 'thread backtrace all', *(word for name in HEAP for word in ('-o', f'p {name}')), str(drive.FRONTEND / 'compositor')], timeout=300)
                (TOP / 'compositor-backtrace.txt').write_text(bt.stdout + bt.stderr)
            (TOP / 'vm-kernel.txt').write_text(sh(['dmesg']).stdout[-20000:])
            outcome['seconds'] = round(time.time() - outcome['started'], 1)
            clean()


if __name__ == '__main__':
    main()
