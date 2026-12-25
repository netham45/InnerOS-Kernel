"""A Vulkan program's window on the desktop, as the television shows it: vkcube (Bazzite has it) on Venus, as an X11 and as a Wayland program, in a window
and fullscreen. The picture is judged, not what the program says: on pf358 all four stayed black while vkcube ran on without an error. 30 s after each
program ends, the core must hold none of its images any more (the first fix kept the four of a fullscreen X11 window for good).

    windows() -> {'X11 window': {'passed': ..., 'said': ...}, ...}      in a running session of drive.py, with its pictures in RUN/shots"""
import re
import time

import drive
from drive import differs, guest, picture, save

PLACE = (160, 120, 800, 600)            # x, y, width, height of the window without its frame, in screen pixels
SCRIPT = '''cat > /tmp/dg-cube.js <<'J'
for (const w of workspace.windowList()) if (/cube/i.test(w.caption + w.resourceClass)) { w.fullScreen = FULL;
  const f = w.frameGeometry, c = w.clientGeometry, s = w.output.devicePixelRatio;       // only the frame can be set, in the desktop's scaled pixels
  if (!FULL) w.frameGeometry = {x: X0 / s + f.x - c.x, y: Y0 / s + f.y - c.y, width: W0 / s + f.width - c.width, height: H0 / s + f.height - c.height}; workspace.activeWindow = w; print("dg-cube"); }
J
n=dg$RANDOM; q=$(command -v qdbus6 || command -v qdbus-qt6 || command -v qdbus)
$q org.kde.KWin /Scripting org.kde.kwin.Scripting.loadScript /tmp/dg-cube.js $n >/dev/null && $q org.kde.KWin /Scripting org.kde.kwin.Scripting.start
sleep 1; $q org.kde.KWin /Scripting org.kde.kwin.Scripting.unloadScript $n >/dev/null'''


def place(full):
    script = SCRIPT.replace('FULL', 'true' if full else 'false')
    for name, value in zip(('X0', 'Y0', 'W0', 'H0'), PLACE):
        script = script.replace(name, str(value))
    return guest(script, 40)


def cut(shot, full):
    """The window's middle nine tenths. A picture has every fourth pixel of the screen both ways."""
    w, h, data = shot
    x, y, ww, wh = (0, 0, w, h) if full else (v // 4 for v in PLACE)
    x, y, ww, wh = x + ww // 20, y + wh // 20, ww * 9 // 10, wh * 9 // 10
    return ww, wh, b''.join(data[((y + row) * w + x) * 3:((y + row) * w + x + ww) * 3] for row in range(wh))


def look(full, seconds=40):
    """The cube is there when the window is mostly not black (vkcube's background is grey) and the picture in it moves."""
    end, seen, before = time.monotonic() + seconds, {'bright': 0.0, 'moved': 0.0}, None
    while time.monotonic() < end:
        time.sleep(1.5)
        shot = picture()
        if not shot:
            continue
        now = cut(shot, full)
        data = now[2]
        seen['bright'] = round(sum(data[i] + data[i + 1] + data[i + 2] > 60 for i in range(0, len(data), 3)) / (len(data) // 3), 3)
        seen['moved'] = round(differs(before, now), 3) if before else 0.0
        before = now
        if seen['bright'] > 0.9 and seen['moved'] > 0.005:
            return True, seen
    return False, seen


def ring():
    return (drive.RUN / 'core-ring.log').read_text(errors='replace')


def held(start):
    """Images the core still waits for 30 s after they were freed, among those it wrote about since `start` in its log. It writes every 5 s."""
    time.sleep(36)
    waits = re.findall(r'gpu retire proof still waiting kind=\d+ res=(\d+) waited_ms=(\d+)', ring()[start:])
    return sorted({int(res) for res, ms in waits if int(ms) >= 30000})


def cube(wsi):
    guest(f'systemd-run --user --quiet --collect --unit=dg-cube -E WAYLAND_DISPLAY -E DISPLAY -E XAUTHORITY '
          f'vkcube --gpu_number 0 --suppress_popups --wsi {wsi} --width {PLACE[2]} --height {PLACE[3]}', 40)
    time.sleep(5)


# A program that ends while its images are on the display: each way gives them back in another order.
ENDS = {'closed': lambda: guest('systemctl --user stop dg-cube; true', 40),
        'killed': lambda: guest('systemctl --user kill -s KILL dg-cube; true', 40),
        'its own quit key': lambda: drive.keys(drive.ESC)}


def windows():
    said, start = {}, len(ring())
    for kind, wsi, end in (('X11', 'xcb', 'killed'), ('Wayland', 'wayland', 'closed')):
        cube(wsi)
        for full in (False, True):
            name = f'{kind} {"fullscreen" if full else "window"}'
            place(full)
            passed, seen = look(full)
            save(f'vulkan-{wsi}-{"full" if full else "window"}')
            said[name] = {'passed': passed, 'said': seen}
        log = guest('journalctl --user -u dg-cube -n 20 --no-pager -o cat; systemctl --user is-active dg-cube', 30) or 'no answer'
        said[f'{kind} device'] = {'passed': 'Selected GPU 0: Virtio-GPU Venus' in log and log.strip().endswith('active') and 'inactive' not in log,
                                  'said': log.strip()[-300:]}
        ENDS[end]()
        time.sleep(3)
    for end in ('closed', 'its own quit key'):
        cube('xcb')
        place(True)
        time.sleep(4)
        ENDS[end]()
        time.sleep(3)
        if (guest('systemctl --user is-active dg-cube; true', 30) or '').strip() == 'active':
            said[f'X11 fullscreen, {end}'] = {'passed': False, 'said': 'it did not end'}
            ENDS['killed']()
    kept = held(start)
    said['the images come back'] = {'passed': not kept, 'said': f'held 30 s after the last program ended: {kept or "none"}'}
    return said
