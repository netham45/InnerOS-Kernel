"""Windows whose every frame has its number on it (game_load.c frames and show), shown every way a picture gets to the television: KWin's pictures straight to
the display, KWin's pictures drawn by our compositor (in the smaller mode), 120 Hz, and each program fullscreen, also over a change of the mode. bed/sony.c writes
down the numbers of every picture the display shows (stamps.log); check.py judges them for the whole run, with those of the game's own window.

In one part another program builds a new shader for each of its frames. KWin's drawing waits for that program's; a window whose next frame got past both
would show it too early, and go back to the frame before.

One window changes only three times a second beside the fast ones: a screen buffer that KWin repaints from a wrong history shows its old number again."""
import time

import drive
from drive import ESC, META, W, guest, keys, mode, move, step

# title, what draws it, its command, its place on the screen
WINDOWS = (('frames a', 'OpenGL on Wayland', 'frames wayland 0', (1000, 60)),
           ('frames b', 'OpenGL on X11', 'frames x11 0', (1000, 380)),
           ('frames c', 'OpenGL on Wayland, slow', 'frames wayland 333', (1000, 700)),
           ('frames d', 'Vulkan on X11', 'show', (100, 60)))
BUILDER = ('frames e', 'OpenGL on Wayland, builds shaders', 'frames wayland 0', (100, 380))
BUILD_MS = 60                               # each of its shaders
PLACE = '''cat > /tmp/dg-frames.js <<'J'
const at = {PLACES};
for (const w of workspace.windowList()) if (at[w.caption]) { const f = w.frameGeometry, c = w.clientGeometry, s = w.output.devicePixelRatio, p = at[w.caption];
  w.keepAbove = true; w.frameGeometry = {x: p[0] / s + f.x - c.x, y: p[1] / s + f.y - c.y, width: f.width, height: f.height}; }
J
n=dg$RANDOM; q=$(command -v qdbus6 || command -v qdbus-qt6 || command -v qdbus)
$q org.kde.KWin /Scripting org.kde.kwin.Scripting.loadScript /tmp/dg-frames.js $n >/dev/null && $q org.kde.KWin /Scripting org.kde.kwin.Scripting.start
sleep 1; $q org.kde.KWin /Scripting org.kde.kwin.Scripting.unloadScript $n >/dev/null'''


def unit(title):
    return 'dg-' + title.replace(' ', '-')


def start(title, command, more=''):
    guest(f"systemd-run --user --quiet --collect --unit={unit(title)} --working-directory=$HOME/game -E WAYLAND_DISPLAY -E DISPLAY -E XAUTHORITY $HOME/game/game_load {command} '{title}' {more}", 40)


def put(windows):
    guest(PLACE.replace('{PLACES}', repr({title: list(place) for title, _, _, place in windows})), 40)


def beside_builder(action):
    title, _, command, _ = BUILDER
    start(title, command, BUILD_MS)
    time.sleep(3)
    put([BUILDER])
    action()
    if guest(f'systemctl --user is-active {unit(title)}; systemctl --user stop {unit(title)}; true', 40).split()[:1] != ['active']:
        raise drive.Dead('the program that builds shaders ended')


def show(title, full):
    guest(f'systemctl --user kill --kill-whom=main -s {"USR1" if full else "USR2"} {unit(title)}; true', 20)


def look(seconds):
    """The pointer goes over the windows meanwhile."""
    end = time.monotonic() + seconds
    while time.monotonic() < end:
        for x in (0.3, 0.6, 0.45):
            move(x, 0.4)


def run(small, big, refresh):
    """[[what, from, until], ...] in seconds since 1970."""
    seen = []

    def part(what, action, seconds):
        start = time.time()
        action()
        look(seconds)
        seen.append([what, round(start, 2), round(time.time(), 2)])
    for title, _, command, _ in WINDOWS:
        start(title, command)
    time.sleep(4)
    if (out := guest('systemctl --user is-active ' + ' '.join(unit(title) for title, *_ in WINDOWS) + '; true', 20) or 'no answer').split() != ['active'] * len(WINDOWS):
        raise drive.Dead(f'the numbered windows did not start: {out.split()}')
    put(WINDOWS)
    part('desktop', lambda: None, 5)
    drive.save('frames')
    beside_builder(lambda: (part('beside a program that builds shaders', lambda: None, 15), drive.save('frames-shaders')))
    part('menu', lambda: (keys(META), time.sleep(1.5), keys(ESC)), 2)
    part('overview', lambda: (keys(META, W), time.sleep(2), keys(ESC)), 2)
    part('smaller mode', mode(small), 6)
    drive.save('frames-small')
    part('full mode', mode(big), 4)
    part('120 Hz', lambda: refresh(120), 4)
    part('60 Hz', lambda: refresh(60), 2)
    for title, what, _, _ in WINDOWS:
        if 'slow' in what:
            continue
        part(f'{what}, fullscreen', lambda: show(title, True), 5)
        drive.save(f'{title.replace(" ", "-")}-full')
        if 'Vulkan' in what:
            part('fullscreen, smaller mode', mode(small), 4)
            part('fullscreen, full mode', mode(big), 4)
        part(f'{what}, window again', lambda: show(title, False), 2)
    title, what, _, _ = WINDOWS[1]
    beside_builder(lambda: part(f'{what}, fullscreen beside a program that builds shaders', lambda: show(title, True), 10))
    guest('systemctl --user stop ' + ' '.join(unit(title) for title, *_ in WINDOWS) + '; true', 40)
    return seen
