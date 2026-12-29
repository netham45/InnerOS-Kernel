"""Windows games' starts under Proton, in a running session of drive.py: the disk's Proton (check.py proton) in Valve's container, started as Steam starts it,
with its own Wine, vkd3d-proton and DXVK. The programs are ours (testbed/desktop/proton/, fixtures/wineapps/), one after the other in one start of Proton:

    copy protection     system calls of its own, the CPU's debug registers, single steps (wine_protection.c)
    files               reads through a completion port that a second thread empties (wine_reads.c)
    controller          XInput sees every press with its stick, and turns the motor (pad_start.c)
    Direct3D 11, 12     a game's start and some hundred frames over the whole screen (d3d11_start.c, d3d12_start.c)

    start(run.py's root, pieces and way_to_display) -> {'proton_files': (True, 'WINE_READS ...'), ...}"""
import json
import re
import struct
import subprocess
import threading
import time

import drive
from drive import SERVER, SSH, guest

PROTON = 'Proton - Experimental'
PRESSES = 24
BATCH = r'''@echo off
wine_protection.exe > protection.txt
echo exit %ERRORLEVEL% >> protection.txt
wine_reads.exe reads.bin port 2000 > files.txt
echo exit %ERRORLEVEL% >> files.txt
pad_start.exe PRESSES > controller.txt
echo exit %ERRORLEVEL% >> controller.txt
d3d11_start.exe d3d11.stop > d3d11.txt
echo exit %ERRORLEVEL% >> d3d11.txt
Borderlands4.exe d3d12.stop copies.bin > d3d12.txt
echo exit %ERRORLEVEL% >> d3d12.txt
'''.replace('PRESSES', str(PRESSES))
# Steam's environment for a game: the number is Borderlands 4's, so Proton and the graphics layers use what they have for it.
RUN = r'''#!/bin/bash
lib=$HOME/steamapps; tool="$lib/common/$1" box=$lib/common/SteamLinuxRuntime_4
export STEAM_COMPAT_CLIENT_INSTALL_PATH=$HOME/.local/share/Steam STEAM_COMPAT_DATA_PATH="$lib/compatdata/$1" STEAM_COMPAT_INSTALL_PATH=$lib/common/start
export VK_ADD_LAYER_PATH=$STEAM_COMPAT_INSTALL_PATH VK_INSTANCE_LAYERS=VK_LAYER_TESTBED_copies COPY_COUNT=$STEAM_COMPAT_INSTALL_PATH/copies.bin
export STEAM_COMPAT_LIBRARY_PATHS=$lib STEAM_COMPAT_TOOL_PATHS="$tool:$box" STEAM_COMPAT_APP_ID=1285190 SteamAppId=1285190 SteamGameId=1285190
mkdir -p "$STEAM_COMPAT_DATA_PATH" "$STEAM_COMPAT_CLIENT_INSTALL_PATH"; cd "$STEAM_COMPAT_INSTALL_PATH"
"$box/_v2-entry-point" --verb=waitforexitandrun -- "$tool/proton" waitforexitandrun "$STEAM_COMPAT_INSTALL_PATH/start.bat"
echo "exit $?" > proton.txt
'''


LAYER = '''{"file_format_version": "1.1.0", "layer": {"name": "VK_LAYER_TESTBED_copies", "type": "GLOBAL", "library_path": "./copy_count.so", "api_version": "1.4.300",
"implementation_version": "1", "description": "counts copies between buffers"}}'''


# into the guest's journal: what KWin thinks of each window, for a game that didn't get to the display
WINDOWS = r'''cat > /tmp/dg-windows.js <<'J'
for (const w of workspace.windowList()) { const f = w.frameGeometry; print("dg-window", w.caption, w.fullScreen, w.active, w.keepAbove, f.x, f.y, f.width, f.height, w.output.devicePixelRatio); }
J
n=dg$RANDOM; q=$(command -v qdbus6 || command -v qdbus-qt6 || command -v qdbus)
$q org.kde.KWin /Scripting org.kde.kwin.Scripting.loadScript /tmp/dg-windows.js $n; $q org.kde.KWin /Scripting org.kde.kwin.Scripting.start; sleep 1; $q org.kde.KWin /Scripting org.kde.kwin.Scripting.unloadScript $n'''

# Class, title and size of each window that shows on the X server.
SHOWN = r'''import ctypes as C
x = C.CDLL('libX11.so.6'); W, P, L, I = C.c_ulong, C.c_void_p, C.c_long, C.c_int
class Attributes(C.Structure):
    _fields_ = [('x', I), ('y', I), ('width', I), ('height', I), ('border', I), ('depth', I), ('visual', P), ('root', W), ('kind', I), ('bit', I), ('win', I), ('store', I),
                ('planes', W), ('pixel', W), ('under', I), ('map', W), ('installed', I), ('state', I), ('all', L), ('yours', L), ('no', L), ('redirect', I), ('screen', P)]
x.XOpenDisplay.restype = P; x.XDefaultRootWindow.restype = W; x.XDefaultRootWindow.argtypes = [P]; x.XInternAtom.restype = W; x.XInternAtom.argtypes = [P, C.c_char_p, I]
x.XQueryTree.argtypes = [P, W, C.POINTER(W), C.POINTER(W), C.POINTER(C.POINTER(W)), C.POINTER(C.c_uint)]; x.XGetWindowAttributes.argtypes = [P, W, C.POINTER(Attributes)]
x.XGetWindowProperty.argtypes = [P, W, W, L, L, I, W, C.POINTER(W), C.POINTER(I), C.POINTER(W), C.POINTER(W), C.POINTER(C.POINTER(C.c_ubyte))]
quiet = C.CFUNCTYPE(I, P, P)(lambda a, b: 0); x.XSetErrorHandler(quiet)          # a window may go while it is looked at
d = x.XOpenDisplay(None)
def text(w, name):
    t, f, n, left, p = W(), I(), W(), W(), C.POINTER(C.c_ubyte)()
    x.XGetWindowProperty(d, w, x.XInternAtom(d, name, 0), 0, 64, 0, 0, C.byref(t), C.byref(f), C.byref(n), C.byref(left), C.byref(p))
    return bytes(p[:n.value]).replace(b'\0', b' ').decode(errors='replace') if p and f.value == 8 else ''
def walk(w):
    a, b, e, c, n = Attributes(), W(), W(), C.POINTER(W)(), C.c_uint()
    if x.XGetWindowAttributes(d, w, C.byref(a)) and a.state == 2 and text(w, b'WM_CLASS'):
        print(text(w, b'WM_CLASS'), '|', text(w, b'_NET_WM_NAME') or text(w, b'WM_NAME'), '|', a.width, a.height)
    if x.XQueryTree(d, w, C.byref(b), C.byref(e), C.byref(c), C.byref(n)):
        for i in range(n.value):
            walk(c[i])
walk(x.XDefaultRootWindow(d))
'''


def steam_is_up(seconds=150):
    """Waits for the window Steam shows once it runs: the desktop starts Steam by itself, and that window comes a minute later in front of whatever is there.
    Over a game it makes the desktop draw the whole screen again: no frame goes to the display itself."""
    subprocess.run([*SSH, 'cat > /tmp/dg-shown.py'], input=SHOWN.encode(), timeout=30, check=True)
    end, shown = time.monotonic() + seconds, ''
    while time.monotonic() < end:
        shown = guest('python3 /tmp/dg-shown.py 2>&1', 30) or ''
        if any('steamwebhelper' in line and int(line.split()[-2]) >= 400 for line in shown.splitlines() if line[-1:].isdigit()):
            return True
        time.sleep(1)
    print(f'no window of Steam after {seconds} s; there are: {shown.splitlines()}', flush=True)
    return False


def prepare(root):
    """The disk becomes Steam's library folder, which Steam and the container write to."""
    root('set -e; mkdir -p /run/proton; mount -o ro /dev/vdd /run/proton; cd /home/bazzite; mkdir -p steamapps/common .proton/up .proton/work; '
         'mount -t overlay -o lowerdir=/run/proton,upperdir=/home/bazzite/.proton/up,workdir=/home/bazzite/.proton/work overlay steamapps/common; '
         'mkdir steamapps/common/start; chown bazzite: steamapps steamapps/common steamapps/common/start')
    with subprocess.Popen(['tar', '-C', '/root/windows', '-cf', '-', '.'], stdout=subprocess.PIPE) as tar:
        subprocess.run([*SSH, 'tar -C steamapps/common/start -xf -'], stdin=tar.stdout, timeout=60, check=True)
    for name, text in ('start.bat', BATCH.replace('\n', '\r\n')), ('start.sh', RUN), ('copy_count.json', LAYER):
        subprocess.run([*SSH, f'cat > steamapps/common/start/{name}; chmod +x steamapps/common/start/{name}'], input=text.encode(), timeout=30, check=True)
    guest("""python3 -c "import array; open('steamapps/common/start/reads.bin', 'wb').write(array.array('Q', range(0, 256 << 20, 8)).tobytes())" """, 60)


def rows(text):
    return [json.loads(line) for line in text.splitlines() if line.startswith('{') and line.rstrip().endswith('}')]


def press(said, done):
    """The controller's part: how long the motor took to answer each press."""
    def pad(button, stick):
        with open(SERVER / 'pad', 'r+b', buffering=0) as f:
            f.write(struct.pack('<I6BB', 0x4000 if button else 0, stick, 128, 128, 128, 0, 0, 1))
            f.seek(11)
            return f.read(1)[0]
    pad(False, 128)
    while pad(False, 128) != 255:                           # the game has found the controller
        if done.wait(0.02):
            return
    for n in range(PRESSES):
        stick = n * 8 + 4
        pad(False, stick)
        time.sleep(0.06)
        start = time.monotonic()
        while pad(True, stick) != (n + 1) * 8 and time.monotonic() - start < 2:
            time.sleep(0.002)
        said.append(round((time.monotonic() - start) * 1000))
        pad(False, stick)
        time.sleep(0.06)


def copies(way):
    """`way`, and three seconds more of the fullscreen game's frames, counted: none may be copied. Two places do that. Our compositor draws a picture that the
    display can't take, and says so. Xwayland copies a frame into a picture of its own unless the game's window has exactly the size of the game's picture;
    then KWin puts Xwayland's picture on the display (a virgl texture), and so it does with a picture it draws itself. The core has a line for each change between
    those and the game's own (Venus blobs): there may be none. A picture sent again, because something behind the game moves, is no copy."""
    log, core, own, end = drive.RUN / 'gpud.log', drive.RUN / 'core-ring.log', lambda: (drive.gpu_stats() or {}).get('sc_blob_binds', 0), time.monotonic() + 15
    # until now the desktop's pictures may have been the direct ones. Each of the game's images is drawn once more when it comes first, while the display takes it.
    start = own()
    while own() < start + 20 and time.monotonic() < end:
        time.sleep(0.2)
    after, core_after, first = log.stat().st_size, core.stat().st_size, drive.gpu_stats()
    time.sleep(3)
    last = drive.gpu_stats()
    drawn = re.findall(r'scanout path=composited reason=(\S+)', log.read_bytes()[after:].decode(errors='replace'))
    others = re.findall(r'gpu sc bind kind=(?!blob)(\S+)', core.read_bytes()[core_after:].decode(errors='replace'))
    if not first or not last:
        return False, f'{way[1]}; no counts from the core'
    shown, own = (last[key] - first[key] for key in ('sc_frames', 'sc_blob_binds'))
    return way[1].startswith('direct') and own >= 10 and not others and not drawn, (
        f"{way[1]}; {shown} frames showed {own} pictures of the game's own" + (f', and others: {others}' if others else ' and no other') + (f', drawn anew: {drawn}' if drawn else ''))


def start(root, pieces, way_to_display):
    prepare(root)
    steam_is_up()
    before = sum(pieces()[0])
    folder = 'steamapps/common/start'
    guest(f'systemd-run --user --quiet --collect --unit=dg-proton -E WAYLAND_DISPLAY -E DISPLAY -E XAUTHORITY '
          f'sh -c \'exec $HOME/{folder}/start.sh "{PROTON}" > $HOME/{folder}/proton.log 2>&1\'', 40)
    seen, answers, done, began_at = {}, [], threading.Event(), time.monotonic()
    hand = threading.Thread(target=press, args=(answers, done))
    hand.start()
    files = lambda: dict(re.findall(r'== (\w+)\.txt ==\n(.*?)(?=^== |\Z)', guest(f'cd {folder}; for f in *.txt; do echo "== $f =="; cat $f; done; true', 20) or '', re.S | re.M))
    began, direct, shown, log = {}, {}, {}, drive.RUN / 'gpud.log'
    while time.monotonic() - began_at < 200:
        out = files()
        for kind in out:
            began.setdefault(kind, round(time.monotonic() - began_at, 1))
            shown.setdefault(kind, log.stat().st_size)
        for kind in ('d3d11', 'd3d12'):
            if '"ready"' in out.get(kind, '') and kind not in direct:
                direct[kind] = copies(way_to_display(before, shown[kind]))
                if not direct[kind][0]:
                    guest(WINDOWS, 30)
                drive.save(f'proton-{kind}')
                guest(f'touch {folder}/{kind}.stop', 20)
        if 'proton' in out:
            break
        time.sleep(0.5)
    else:
        guest('systemctl --user kill -s KILL dg-proton; true', 20)
        out = files()
    done.set()
    hand.join(60)
    (SERVER / 'pad').write_bytes(bytes(16))                 # unplugged
    (drive.RUN / 'proton.log').write_text(
        (guest(f'cat {folder}/proton.log', 20) or '') + ''.join(f'\n== {kind}\n{text}' for kind, text in out.items()))

    ended = lambda kind: out.get(kind, '').rstrip().endswith('exit 0')
    last = lambda kind: out.get(kind, 'it did not start').strip()[-300:]
    protection = {part: state for part, state in re.findall(r'^PROTECTION (\w+) (\w+)', out.get('protection', ''), re.M)}
    seen['proton_protection'] = ended('protection') and set(protection) == {'step', 'debug', 'direct'}, protection if ended('protection') else last('protection')
    read = re.search(r'WINE_READS .*', out.get('files', ''))
    seen['proton_files'] = ended('files') and bool(read), read[0].strip() if read else last('files')
    slow = sorted(answers)[len(answers) * 9 // 10] if answers else None
    seen['proton_controller'] = ended('controller') and len(answers) == PRESSES and slow <= 100, f'{last("controller")}; the motor answered 9 of 10 within {slow} ms'
    ways = {}
    for kind in ('d3d11', 'd3d12'):
        way = direct.get(kind, (False, 'no frames'))
        told = {key: value for row in rows(out.get(kind, '')) for key, value in row.items()}
        ways[kind] = way[1]
        seen[f'proton_{kind}'] = ended(kind), {**told, **({} if ended(kind) else {'end': last(kind)})}
    # `told` is Direct3D 12's: the answers of an AMD APU on Windows, with which a game gets its depth buffer and copies none of its buffers
    memory = {key: told.get(key) for key in ('uma', 'coherent', 'depth_buffer', 'buffer_copies', 'wrong')}
    seen['proton_no_copies'] = ended('d3d12') and memory == {'uma': 1, 'coherent': 0, 'depth_buffer': True, 'buffer_copies': 0, 'wrong': 0}, memory
    # with a display KWin has no setting for: the scale it picks must give the game's window exactly the display's size (core/dev/dev_gpu_edid.inc)
    seen['proton_display'] = all(way[0] for way in direct.values()) and len(direct) == 2, ways
    print(json.dumps({'proton': {'all': round(time.monotonic() - began_at, 1), **began}}), flush=True)
    return seen
