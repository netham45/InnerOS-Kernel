#!/usr/bin/env python3
"""B9 guest-side gate (docs/PS5_WAYLAND_VENUS_PULSE_PLAN.md 3.2, 5.2, 5.6): the nested-Plasma acceptance on stock Ubuntu 24.04 (Plasma 5.27), run inside the SAME machinery as the B7/B8 gates
(scripts/core-session.py: stock Ubuntu under the core with the Wayland bridge, Venus and the Pulse passthrough, `lklctl boot --no-oracle`; FreeBSD side = sway headless (the OUTER compositor),
a real PulseAudio, the stand-in Venus server; the login session is started by SPAWN of `systemd-run -p PAMName=login` with WAYLAND_DISPLAY = the bridge socket and the C19 session variables).
The session command is `startplasma-wayland` (plan C4, fixtures/plasma/b9-session.sh) instead of B7's nested weston.

    core-b9.py [desktop] [--slot N] [--tier 14] --blob BLOB [--output FILE]     the main mode (default)
    core-b9.py capacity  [--slot N] [--tier 14] --blob BLOB [--output FILE]     plan 5.6 check 6: a SECOND boot with `lklctl boot --gpu-contexts 2`; two Vulkan clients hold the quota,
                                                                                 a third must fail cleanly (llvmpipe fallback or no device), the kernel survives
    core-b9.py selfcheck                                                        no VM: planned steps vs asserted steps, the evdev typing model, the pixel tool and test, shell syntax

What desktop proves (plan 5.6 checks 1, 2, 4, 5-stability; the D3D rows are B8's, the degrade rows B13's; every row below is a q.check of PLANNED, independent verdict rows are q.gate'd so one
finding never hides the rest; the logout / leak rows come first):
 1. Desktop: kwin_wayland (nested on the bridge socket) and plasmashell run as the session user; grim of the OUTER sway shows a panel-height strip at the bottom of the nested window whose dominant
    colour differs from the wallpaper area's, with a wallpaper present (fixtures/plasma/ppm_regions.c, definition in pixel_test); a later capture differs; no crash lines for them in
    /tmp/session.log, the user journal, the UID's system journal and the kernel log.  Recorded: loginctl Type/Class/Desktop/Active/Seat, plasmashell/kwin versions, KWin's supportInformation
    (compositing backend, renderer strings), the package versions.
 2. Konsole launched BY TYPING: `wtype` (FreeBSD package) against the OUTER sway sends Alt+F2 (KRunner; the chords of B9_KRUNNER_KEYS are tried in order), `konsole`, Return; then `echo LKLB9$((6*7)) > /tmp/b9-typed`
    + Return into the Konsole window: the proof is the file's content (the arithmetic evaluated => every character arrived) and a changed outer capture.  Dolphin the same way (a systemd-run --user fallback,
    recorded, when KRunner does not start it), with a window pixel change.  Clipboard: wl-copy / wl-paste on the nested KWin's socket (the outer clipboard bridge is not in scope).
    WHY raw evdev codes: KWin's nested Wayland backend forwards the outer compositor's wl_keyboard key CODES but ignores its keymap and modifier events (kwin 5.27 backends/wayland), and wtype numbers its
    keysyms in order of first use: so the gate declares wtype's keymap in evdev order and presses Shift/Alt as keys (type_events / wtype_args; B9_TYPE_MODE=text uses wtype's own text and -M modifiers instead).
 3. Vulkan: `vkcube` 600 frames on the nested KWin's socket (name found from $XDG_RUNTIME_DIR/wayland-*) on the Venus adapter (adapter string recorded); es2gears_wayland / glxgears recorded as llvmpipe
    (a diagnostic, never gating).
 4. Audio: WirePlumber's default sink is virtio-snd and pw-play through the DEFAULT route reaches the FreeBSD null sink's monitor with >= 97 % bit-identical frames (B7's logic).
 5. Stability: B9_LOAD_MIN minutes (default 10) of vkcube + es2gears_wayland + a pw-play loop (transient user units) with periodic typing into a Konsole from the FreeBSD side; kwin_wayland and plasmashell
    keep their PIDs; then `loginctl terminate-session`, the outer capture is empty again, the user manager is stopped, bridge window slots/objs <= baseline, conns 0, snd streams 0, gpu ctx/blobs/mapped/fences 0, core alive.

Knobs (environment): SESSION_ROOT_GB (14; 10 for capacity), B9_RAM_MIB (3072), B9_LOAD_MIN (10; a short value for dry runs), B9_LOAD_TICK (30 s), B9_DESKTOP_WAIT (900 s: session start -> kwin_wayland +
plasmashell + nested socket), B9_PIXEL_WAIT (300 s: -> panel and wallpaper in the outer capture), B9_KWIN_COMPOSE (empty: KWin's default; `Q` = QPainter, set ONLY in the session's systemd-run
--setenv and recorded: KWin 5.27's Wayland backend offers OpenGL compositing only when the outer compositor has zwp_linux_dmabuf_v1 and a GBM device opens on /dev/dri/renderD128, and the outer
sway (pixman) has no dmabuf, so KWin is expected to pick QPainter by itself and `Q` should change nothing: b9-kwin-info records "Compositing Type"), B9_SESSION_ENV ("K=V K=V" more --setenv), B9_KRUNNER_KEYS (alt+f2,alt+space), B9_TYPE_MODE (evdev|text), B9_KBD_KEEPALIVE (1: a wtype that holds a virtual keyboard
so KWin's wl_keyboard exists before the first key), B9_APT_RECOMMENDS (1: install with recommends), B9_APT_EXTRA / B9_APT_PACKAGES (extra / replacement Plasma package list), B9_GPU_CONTEXTS (capacity: 2),
B9_CAPACITY_HOLD (seconds the capacity holders keep their instance, 900), SESSION_VK_INTERIM (as B7/B8).  The tree this runs from is synced to the VM: run it from a frozen copy.
"""
import ast
import importlib.util
import json
import os
import re
import shlex
import subprocess
import sys
import tempfile
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parent

MODES = ('desktop', 'capacity', 'degrade', 'gaming', 'selfcheck')
MODE = sys.argv.pop(1) if len(sys.argv) > 1 and sys.argv[1] in MODES else 'desktop'
# Plasma needs room: core-session.py reads SESSION_ROOT_GB when it is imported (SessionGate.run grows the private root image to it, grow_root resizes the filesystem to it)
STOCK_DISTROS = ('steamos', 'bazzite')       # B14: immutable distributions run as shipped (no package installs; their own display manager, session switch and tools)
os.environ.setdefault('SESSION_ROOT_GB', '10' if MODE in ('capacity', 'degrade') else '14')
if os.environ.get('B9_DISTRO') in STOCK_DISTROS:
    os.environ['SESSION_ROOT_GB'] = os.environ.get('SESSION_ROOT_GB_STOCK', '25' if os.environ['B9_DISTRO'] == 'bazzite' else '18')        # the whole stock disk (the image is 15.4 / 24 GB sparse) plus room for the home partition's growth
if MODE == 'degrade':
    os.environ['SESSION_GPU'] = 'off'
# B13: B9_DISTRO=debian13|arch|fedora43 runs this same gate on that distribution's stock disk image (scripts/distro/guest_image.py via K5_DISTRO; Ubuntu 24.04 is the default and unchanged)
DISTRO_NAME = os.environ.get('B9_DISTRO', 'ubuntu')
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


cs = load('core_session_for_b9', 'core-session.py')
snd, cb, k5, common, wu = cs.snd, cs.cb, cs.k5, cs.common, cs.wu

USER = cs.SESSION_USER
FIXTURES = ROOT / 'fixtures/plasma'
HOST_SOURCES = ('fixtures/plasma/ppm_regions.c',)
B9_DIR = f'/home/{USER}/b9'
B9_SH = f'{B9_DIR}/b9-guest.sh'
B9_SESSION_SH = f'{B9_DIR}/b9-session.sh'
VK_HOLD = f'{B9_DIR}/vk_hold.py'
GUEST_FILES = ('b9-guest.sh', 'b9-session.sh', 'vk_hold.py')
REGIONS = '/tmp/ppm_regions'
WTYPE = '/usr/local/bin/wtype'
GRIM = '/usr/local/bin/grim'

RAM_MIB = int(os.environ.get('B9_RAM_MIB', '2048'))
APP_WINDOW_WAIT = int(os.environ.get('B9_APP_WINDOW_WAIT', '90'))      # seconds a new application window may take to show in the outer capture
LOAD_MIN = float(os.environ.get('B9_LOAD_MIN', '10'))
LOAD_TICK = int(os.environ.get('B9_LOAD_TICK', '30'))
DESKTOP_WAIT = int(os.environ.get('B9_DESKTOP_WAIT', '900'))
PIXEL_WAIT = int(os.environ.get('B9_PIXEL_WAIT', '300'))
KWIN_COMPOSE = os.environ.get('B9_KWIN_COMPOSE', '')
SESSION_ENV = os.environ.get('B9_SESSION_ENV', '').split()
KRUNNER_KEYS = [chord for chord in os.environ.get('B9_KRUNNER_KEYS', 'alt+f2,alt+space').split(',') if chord]
TYPE_MODE = os.environ.get('B9_TYPE_MODE', 'evdev')
KBD_KEEPALIVE = os.environ.get('B9_KBD_KEEPALIVE', '1') != '0'
CONTEXTS = int(os.environ.get('B9_GPU_CONTEXTS', '2'))
CAPACITY_HOLD = int(os.environ.get('B9_CAPACITY_HOLD', '900'))
KRUNNER_OPEN_S = 4.0         # after the chord: KRunner's window comes up
KRUNNER_MATCH_S = 4.0        # after the typed name: the matches arrive
TYPED_FILE = '/tmp/b9-typed'
TYPED_TEXT = 'echo LKLB9$((6*7)) > ' + TYPED_FILE
TYPED_EXPECT = 'LKLB942'
LOAD_TYPED_FILE = '/tmp/b9-load-typed'

# The pixel test (pixel_test): thresholds of the outer capture of the nested desktop
PIXEL_MIN_OTHER = 0.02       # at least this fraction of the screen is not the most common colour
PIXEL_MIN_DISTINCT = 8       # distinct colours on the whole screen
PIXEL_WALL_DISTINCT = 16     # a wallpaper band with this many colours is a wallpaper (a flat wallpaper must differ from the empty screen's colour instead)
PIXEL_PANEL_PM = 300         # permille of the panel band covered by its dominant colour (an opaque panel: the band is the panel's rows)
PIXEL_EDGE_X10 = 80          # ... or: the strongest horizontal edge in the window's bottom 96 rows is a mean per-channel step of >= 8.0 (a translucent panel over a gradient wallpaper)
PIXEL_EDGE_ROWS = (24, 120)  # ... lying 24..120 rows above the window's bottom edge (the panel is 44 px high at scale 1)
PIXEL_COLOUR_DELTA = 16      # per-channel distance that makes two dominant colours "different"
PIXEL_WINDOW_DIFF = 20000    # pixels that must change in the outer capture when a window (Konsole, Dolphin) opens

# Per distribution: the package manager's update / install command prefixes ({packages} follows), the audio/Vulkan base and the Plasma set.  `pre` / `post` bracket the Plasma install
# (Debian family: policy-rc.d keeps services from starting while dpkg configures; the display manager is masked afterwards).
DISTROS = dict(
    ubuntu=dict(
        update='sudo -n apt-get -o APT::Update::Error-Mode=any update',
        install='sudo -n env DEBIAN_FRONTEND=noninteractive apt-get install -y',
        base='vulkan-tools mesa-vulkan-drivers mesa-utils-bin alsa-utils pipewire pipewire-pulse pipewire-alsa wireplumber dbus-user-session libpam-systemd libglib2.0-bin',
        plasma='kde-plasma-desktop plasma-workspace-wayland kwin-wayland kwayland-integration qtwayland5 xwayland breeze plasma-workspace-wallpapers kde-cli-tools systemsettings '
               'konsole dolphin wl-clipboard qdbus-qt5 fonts-dejavu-core',
        recommends_flag='--no-install-recommends', vulkan='mesa-vulkan-drivers vulkan-tools libvulkan1 python3', egl='mesa-utils', debug='gdb', plasma_major=5),
    debian13=dict(
        update='sudo -n apt-get -o APT::Update::Error-Mode=any update',
        install='sudo -n env DEBIAN_FRONTEND=noninteractive apt-get install -y',
        base='vulkan-tools mesa-vulkan-drivers mesa-utils-bin alsa-utils pipewire pipewire-pulse pipewire-alsa wireplumber dbus-user-session libpam-systemd libglib2.0-bin',
        plasma='kde-plasma-desktop plasma-workspace kwin-wayland qt6-wayland xwayland breeze plasma-workspace-wallpapers kde-cli-tools systemsettings '
               'konsole dolphin wl-clipboard qdbus-qt6 fonts-dejavu-core',
        recommends_flag='--no-install-recommends', vulkan='mesa-vulkan-drivers vulkan-tools libvulkan1 python3', egl='mesa-utils', debug='gdb', plasma_major=6),
    arch=dict(
        update='sudo -n pacman -Sy --noconfirm',
        install='sudo -n pacman -S --noconfirm --needed',
        base='vulkan-tools vulkan-virtio mesa-utils alsa-utils pipewire pipewire-pulse pipewire-alsa wireplumber',
        plasma='plasma-desktop plasma-workspace kwin breeze plasma-workspace-wallpapers kde-cli-tools systemsettings konsole dolphin xorg-xwayland qt6-wayland wl-clipboard qt6-tools ttf-dejavu milou plasma-pa',
        recommends_flag='', vulkan='vulkan-virtio vulkan-tools python', egl='mesa-utils', debug='gdb', plasma_major=6),
    fedora43=dict(
        update='sudo -n dnf -y makecache',
        install='sudo -n dnf -y install --setopt=install_weak_deps=False --disablerepo=fedora-cisco-openh264',      # codecs.fedoraproject.org is IPv6-only: the core's NAT netdev is IPv4
        base='vulkan-tools mesa-vulkan-drivers mesa-dri-drivers mesa-demos egl-utils alsa-utils pipewire pipewire-utils pipewire-pulseaudio pipewire-alsa wireplumber',
        plasma='plasma-desktop plasma-workspace kwin konsole dolphin kde-cli-tools plasma-systemsettings breeze-icon-theme plasma-workspace-wallpapers xorg-x11-server-Xwayland '
               'qt6-qtwayland wl-clipboard qt6-qttools dejavu-sans-fonts plasma-milou plasma-pa',
        recommends_flag='', vulkan='mesa-vulkan-drivers vulkan-tools vulkan-loader python3', egl='egl-utils', debug='gdb', plasma_major=6),
)
DISTROS.update(
    steamos=dict(update=':', install=':', base='', plasma='', recommends_flag='', vulkan='', egl='', debug=':', plasma_major=6, stock=True),
    bazzite=dict(update=':', install=':', base='', plasma='', recommends_flag='', vulkan='', egl='', debug=':', plasma_major=6, stock=True),
)
DISTRO = DISTROS[DISTRO_NAME]
STOCK = bool(DISTRO.get('stock'))
TERM_APP = 'ptyxis' if DISTRO_NAME == 'bazzite' else 'konsole'      # the terminal the distribution ships (Bazzite KDE: Ptyxis, no Konsole); the proof rows keep their b9-konsole-* names
STOCK_PASSWORD = os.environ.get('B9_STOCK_PASSWORD', 'lkl-g-k1')
# B9_ROUTE=kms (plan 3.22, route K): the distribution's OWN display manager and KWin DRM backend on the core's virtio-gpu scanout (`lklctl boot --gpu-scanout --gpu-display`, the outer sway shows
# the scanout), login typed through the core's virtio-input keyboard, instead of the nested session; every desktop row of this gate is then judged on that session.  The outer-clipboard rows
# (b9-paste-*) do not apply (no outer Wayland connection of the guest: a recorded gap, WaylandPlanner).
ROUTE = os.environ.get('B9_ROUTE', 'nested')
assert ROUTE in ('nested', 'kms'), ROUTE
KMS_PASSWORD = os.environ.get('B9_KMS_PASSWORD', 'lkl-g-k1')
KMS_SCANOUT = os.environ.get('B9_KMS_SCANOUT', '1280x720@60')
KMS_PACKAGES = dict(
    ubuntu='sddm sddm-theme-breeze xserver-xorg-core xauth libdrm-tests',
    debian13='sddm sddm-theme-breeze xserver-xorg-core xserver-xorg-input-libinput x11-xserver-utils xauth libinput-bin libdrm-tests',
    arch='sddm sddm-kcm libinput libdrm',
    fedora43='sddm sddm-wayland-plasma sddm-breeze',
    steamos='', bazzite='',
)[DISTRO_NAME]
BASE_PACKAGES = DISTRO['base']
PLASMA_PACKAGES = DISTRO['plasma']
if os.environ.get('B9_APT_PACKAGES'):
    PLASMA_PACKAGES = os.environ['B9_APT_PACKAGES']
PLASMA_PACKAGES += ' ' + os.environ.get('B9_APT_EXTRA', '')
APT_RECOMMENDS = '' if os.environ.get('B9_APT_RECOMMENDS') == '1' else DISTRO['recommends_flag']
DEBIAN_FAMILY = DISTRO['install'].find('apt-get') >= 0
REQUIRED_BINARIES = ('startplasma-wayland', 'kwin_wayland', 'plasmashell', TERM_APP, 'dolphin', 'wl-copy', 'wl-paste', 'vkcube', 'vulkaninfo', 'pw-play', 'wpctl')
if STOCK:      # nothing is installed into a stock image: what it does not ship is recorded (b9-binaries), not required
    REQUIRED_BINARIES = tuple(b for b in REQUIRED_BINARIES if b not in os.environ.get('B9_STOCK_OPTIONAL', 'wl-copy wl-paste').split())

PLANNED = {
    'desktop': [
        'session-root-grown', 'b9-endpoint-added', 'b9-empty-screen', 'b9-packages', 'b9-session-started', 'b9-session-active', 'b9-desktop-up',
        'b9-session-logout', 'b9-window-gone', 'b9-no-leak',
        'b9-desktop-processes', 'b9-desktop-pixels', 'b9-desktop-changes', 'b9-no-crash-lines',
        'b9-konsole-by-keys', 'b9-konsole-typed', 'b9-dolphin-window', 'b9-clipboard', 'b9-paste-outer-to-guest', 'b9-paste-guest-to-outer', 'b9-paste-relays',
        'b9-vulkan-venus', 'b9-vkcube-600', 'b9-vkcube-venus-adapter',
        'b9-wireplumber-default-sink', 'b9-default-route-played', 'b9-default-route-tone',
        'b9-load-survived', 'b9-load-typing', 'b9-load-vkcube', 'b9-load-audio',
        'end-core-alive',
    ],
    'degrade': [
        'session-root-grown', 'b9d-packages', 'b9d-no-gpu-device', 'b9d-vulkan-software', 'b9d-client-software', 'b9d-egl-software', 'b9d-no-hang', 'end-core-alive',
    ],
    'gaming': [
        'session-root-grown', 'b9-endpoint-added', 'b14-gaming-session', 'b14-gaming-processes', 'b14-gaming-bootstrap', 'b14-gaming-pixels', 'b14-gaming-stable', 'b14-gaming-logout', 'b14-gaming-no-leak', 'end-core-alive',
    ],
    'capacity': [
        'session-root-grown', 'b9c-packages', 'b9c-venus-visible', 'b9c-two-held', 'b9c-third-clean', 'b9c-third-counters', 'b9c-recovers', 'b9c-no-leak', 'end-core-alive',
    ],
}
UBUNTU_KMS_STEPS = ('b9-kms-greeter-session-selected', 'b9-kms-wayland-session')
if DISTRO_NAME == 'ubuntu' and ROUTE == 'kms':
    PLANNED['desktop'].extend(UBUNTU_KMS_STEPS)
STEAMOS_GAMING_STEPS = ('b14-gaming-staged-update', 'b14-gaming-first-pid1-exited',
                        'b14-gaming-reboot-bridge', 'b14-gaming-reboot-same-disk',
                        'b14-gaming-post-reboot-session')
if DISTRO_NAME == 'steamos':
    PLANNED['gaming'].extend(STEAMOS_GAMING_STEPS)
KMS_NOT_APPLICABLE = ('b9-paste-outer-to-guest', 'b9-paste-guest-to-outer', 'b9-paste-relays')          # the outer-clipboard rows of the nested route
# steps asserted by cs.SessionGate itself (found by selfcheck in core-session.py)
IMPLICIT = {'session-root-grown'}
GATE_FUNCTIONS = {'desktop': ('desktop_gate', 'wait_desktop', 'konsole_proof', 'load_phase', 'audio_route', 'kms_login'), 'capacity': ('capacity_gate',), 'degrade': ('degrade_gate',), 'gaming': ('gaming_gate', 'gaming_reboot_same_disk')}


# ---------------------------------------------------------------------------------------------------------------------------------------------------------------------------------
# the gate class
# ---------------------------------------------------------------------------------------------------------------------------------------------------------------------------------
class B9Gate(cs.SessionGate):
    contexts = 0        # `lklctl boot --gpu-contexts N` (0: the core's default)

    def control(self, step, *arguments, required=True):
        if step == 'boot':
            self.invoke('sync-b9-fixtures', 'sync', *HOST_SOURCES)
            self.run('build-b9-native', f'cc -O2 -Wall -Wextra -o {REGIONS} {common.GUEST}/{HOST_SOURCES[0]}', 120, setup_transport=True)
            if self.contexts:
                arguments = arguments + ('--gpu-contexts', str(self.contexts))
            if ROUTE == 'kms':
                arguments = arguments + ('--gpu-scanout', KMS_SCANOUT, '--gpu-display', cb.SERVER_DIR, 'wayland-0')
        return super().control(step, *arguments, required=required)

    def run(self, step, command, limit=120, required=True, *, setup_transport=False):
        if step == 'boot':
            # The base gate assembled the exact BOOT argv (stock mounts, same
            # private disk, display and sound).  Reuse it for a cold reboot;
            # no second fixture setup or substituted distribution image.
            self.reboot_command = command
        return super().run(step, command, limit, required, setup_transport=setup_transport)


def verdict(q, name, condition, details=None):
    """An independent row: a failing verdict is recorded (assertion + gate rows) and the gate goes on, so one finding never hides the rows after it; the run still ends failed."""
    return q.gate(name, lambda: q.check(name, condition, details))


def gpu_row(rows):
    return next((r for r in rows if r.get('operation') == 'gpu'), {})


SESSION = {}            # facts read from the running session: 'dbus' = the DBUS_SESSION_BUS_ADDRESS the session command was given (when it is not the user manager's own bus)


def guest_env(**extra):
    env = dict(HOME=f'/home/{USER}', B9_DIR=B9_DIR, B9_GPU_FILTER='Venus')
    if SESSION.get('dbus'):
        env['DBUS_SESSION_BUS_ADDRESS'] = SESSION['dbus']          # Plasma's D-Bus services (KWin, Klipper) live on the bus of the session, which startplasma may have made itself
    if os.environ.get('SESSION_VK_INTERIM') == '1':
        env['VK_LOADER_DRIVERS_DISABLE'] = '*asahi*'          # the B7 gate's labelled interim variable (a core without virtio-PCI)
    env.update(extra)
    return ' '.join(f'{key}={shlex.quote(value)}' for key, value in env.items())


def b9(q, step, *subcommands, limit=120, **env):
    """fixtures/plasma/b9-guest.sh SUBCOMMAND as the session user, in the user's session environment."""
    return q.as_user(step, f'export {guest_env(**env)}; ' + '; '.join(f'{B9_SH} {sub}' for sub in subcommands), limit, required=False)


def proc_pids(out):
    return {m.group(1): [int(x) for x in m.group(2).split(',') if x] for m in re.finditer(r'^B9_PROC (\S+) pids=([0-9,]*)', out, re.M)}


def pids_of(q, step, name):
    out = q.gssh(step, f'pgrep -u {USER} -x {name} || true', 30, required=False)
    return {int(x) for x in out.split() if x.isdigit()}


# ---------------------------------------------------------------------------------------------------------------------------------------------------------------------------------
# typing: wtype against the OUTER sway
# ---------------------------------------------------------------------------------------------------------------------------------------------------------------------------------
# KWin's nested Wayland backend gets the outer compositor's wl_keyboard key CODES (evdev) and applies its OWN keymap (US unless configured); it ignores the outer keymap and the modifier events.
# wtype numbers the keysyms of its command line in order of first use (1, 2, ...) and sends that number as the evdev key code (explicit -P/-p/-k commands send the number itself; a text-only
# invocation would remap onto "printable" codes, still not the ones of KWin's layout).  So a call declares the keymap first, in evdev order, with one `-p KEYSYM` per code up to the largest one
# used (each a distinct keysym; the release of a key that is not pressed is harmless), and then presses/releases the real keys by name: key N of the call IS evdev code N.
UNSHIFTED = {c: 2 + i for i, c in enumerate('1234567890')}
UNSHIFTED.update({'-': 12, '=': 13, '[': 26, ']': 27, ';': 39, "'": 40, '`': 41, '\\': 43, ',': 51, '.': 52, '/': 53, ' ': 57})
UNSHIFTED.update({c: 16 + i for i, c in enumerate('qwertyuiop')})
UNSHIFTED.update({c: 30 + i for i, c in enumerate('asdfghjkl')})
UNSHIFTED.update({c: 44 + i for i, c in enumerate('zxcvbnm')})
SHIFTED = {c: 2 + i for i, c in enumerate('!@#$%^&*()')}
SHIFTED.update({'_': 12, '+': 13, '{': 26, '}': 27, ':': 39, '"': 40, '~': 41, '|': 43, '<': 51, '>': 52, '?': 53})
SHIFTED.update({c.upper(): code for c, code in UNSHIFTED.items() if c.isalpha()})
KEY_SHIFT, KEY_ALT, KEY_CTRL, KEY_META, KEY_RETURN, KEY_ESC = 42, 56, 29, 125, 28, 1
KEYSYM = {1: 'Escape', 12: 'minus', 13: 'equal', 14: 'BackSpace', 15: 'Tab', 26: 'bracketleft', 27: 'bracketright', 28: 'Return', 29: 'Control_L', 39: 'semicolon', 40: 'apostrophe', 41: 'grave',
          42: 'Shift_L', 43: 'backslash', 51: 'comma', 52: 'period', 53: 'slash', 54: 'Shift_R', 56: 'Alt_L', 57: 'space', 87: 'F11', 88: 'F12', 125: 'Super_L'}
KEYSYM.update({2 + i: c for i, c in enumerate('1234567890')})
KEYSYM.update({16 + i: c for i, c in enumerate('qwertyuiop')})
KEYSYM.update({30 + i: c for i, c in enumerate('asdfghjkl')})
KEYSYM.update({44 + i: c for i, c in enumerate('zxcvbnm')})
KEYSYM.update({59 + i: f'F{i + 1}' for i in range(10)})
CHORD_KEYS = {'alt': KEY_ALT, 'ctrl': KEY_CTRL, 'control': KEY_CTRL, 'shift': KEY_SHIFT, 'meta': KEY_META, 'super': KEY_META, 'logo': KEY_META, 'win': KEY_META,
              'return': KEY_RETURN, 'enter': KEY_RETURN, 'esc': KEY_ESC, 'escape': KEY_ESC, 'space': 57, 'tab': 15, 'backspace': 14}
CHORD_KEYS.update({f'f{i + 1}': 59 + i for i in range(10)})
CHORD_KEYS.update({'f11': 87, 'f12': 88})
CHORD_KEYS.update({c: code for c, code in UNSHIFTED.items() if len(c) == 1 and c.isalnum()})
MODIFIER_NAMES = ('alt', 'ctrl', 'control', 'shift', 'meta', 'super', 'logo', 'win')


def keysym_name(code):
    """The keysym wtype declares for evdev CODE: a real name where the gate presses it, a distinct filler (a Unicode keysym) elsewhere."""
    return KEYSYM.get(code, 'U%04X' % (0x4E00 + code))


def type_events(text):
    """[(press|release, evdev code)] typing TEXT on a US keyboard ('\\n' is Return)."""
    events = []
    for ch in text:
        if ch == '\n':
            events += [('press', KEY_RETURN), ('release', KEY_RETURN)]
        elif ch in UNSHIFTED:
            events += [('press', UNSHIFTED[ch]), ('release', UNSHIFTED[ch])]
        elif ch in SHIFTED:
            events += [('press', KEY_SHIFT), ('press', SHIFTED[ch]), ('release', SHIFTED[ch]), ('release', KEY_SHIFT)]
        else:
            raise ValueError(f'no US-layout key for {ch!r}')
    return events


def chord_events(chord):
    """[(press|release, code)] for 'alt+f2'-style CHORD: modifiers pressed in order, the key tapped, the modifiers released in reverse."""
    names = [part.strip().lower() for part in chord.split('+')]
    codes = [CHORD_KEYS[name] for name in names]
    mods = [code for name, code in zip(names, codes) if name in MODIFIER_NAMES]
    keys = [code for name, code in zip(names, codes) if name not in MODIFIER_NAMES]
    if not keys:
        keys, mods = mods[-1:], mods[:-1]
    return [('press', m) for m in mods] + [e for k in keys for e in (('press', k), ('release', k))] + [('release', m) for m in reversed(mods)]


def wtype_args(events, gap_ms=12):
    """The argument list of ONE wtype call that sends EVENTS as evdev key codes (see above)."""
    top = max(code for _, code in events)
    args = []
    for code in range(1, top + 1):
        args += ['-p', keysym_name(code)]
    for action, code in events:
        args += ['-P' if action == 'press' else '-p', keysym_name(code), '-s', str(gap_ms)]
    return args


def wtype_model(args):
    """A model of wtype's command-line handling (main.c parse_args / run_key): the [(press|release, key code)] a call sends, declarations (`-p` of a keysym on its first use) included."""
    registry, sent = [], []
    it = iter(args)
    for flag in it:
        if flag in ('-P', '-p'):
            sym = next(it)
            if sym not in registry:
                registry.append(sym)
            sent.append(('press' if flag == '-P' else 'release', registry.index(sym) + 1, sym))
        elif flag == '-s':
            next(it)
        else:
            raise ValueError(f'the model knows only -P -p -s, not {flag}')
    return sent


def decode_us_layout(events):
    """What KWin's US layout makes of EVENTS (Shift_L held or not)."""
    inverse = {(code, False): ch for ch, code in UNSHIFTED.items()}
    inverse.update({(code, True): ch for ch, code in SHIFTED.items()})
    out, shift = '', False
    for action, code in events:
        if code == KEY_SHIFT:
            shift = action == 'press'
        elif action == 'press':
            out += '\n' if code == KEY_RETURN else inverse[(code, shift)]
    return out


def sway_command(*argv):
    """A command as the sway user against the OUTER compositor's socket."""
    inner = shlex.join(['env', f'XDG_RUNTIME_DIR={cb.SERVER_DIR}', 'WAYLAND_DISPLAY=wayland-0', *argv])
    return f'su -m {cb.SWAY_USER} -c {shlex.quote(inner)}'


def text_mode_args(chord=None, text=None):
    """B9_TYPE_MODE=text: wtype's own modifiers (-M/-m) and literal text (only right when the nested compositor honours the outer keymap)."""
    if chord is not None:
        names = [part.strip() for part in chord.split('+')]
        mods = [n for n in names if n.lower() in MODIFIER_NAMES]
        keys = [n for n in names if n.lower() not in MODIFIER_NAMES]
        mapped = {'esc': 'Escape', 'enter': 'Return'}
        return [x for m in mods for x in ('-M', 'logo' if m.lower() in ('meta', 'super', 'win') else m.lower())] + [x for k in keys for x in ('-k', mapped.get(k.lower(), k))] + \
               [x for m in reversed(mods) for x in ('-m', 'logo' if m.lower() in ('meta', 'super', 'win') else m.lower())]
    return ['-d', '15', '--', text]


def send_input_keys(q, step, events, gap_s=0.03):
    """Route K: EVENTS ([(press|release, evdev code)]) through the core's virtio-input keyboard (`lklctl input keyboard <EV_KEY code value>...`, one call per event so KWin sees them paced)."""
    lklctl = f'{common.GUEST}/tools/lklctl/lklctl'
    script = '; '.join(f'{lklctl} input keyboard 1 {code} {1 if action == "press" else 0} >/dev/null; sleep {gap_s}' for action, code in events)
    try:
        q.mgmt(step, script, 180)
        return True, ''
    except (common.Failure, subprocess.SubprocessError, OSError) as error:
        return False, str(error)[-400:]


def send_input_tablet_click(q, step, x, y, width, height):
    """Click a guest scanout coordinate with the core's absolute virtio-input tablet."""
    lklctl = f'{common.GUEST}/tools/lklctl/lklctl'
    px, py = round(x * 32767 / width), round(y * 32767 / height)
    try:
        q.mgmt(step, f'{lklctl} input tablet 3 0 {px} 3 1 {py}; '
               f'{lklctl} input tablet 1 272 1; sleep 0.1; {lklctl} input tablet 1 272 0', 60)
        return True, ''
    except (common.Failure, subprocess.SubprocessError, OSError) as error:
        return False, str(error)[-400:]


def send_keys(q, step, *, chord=None, text=None, escape=False):
    """Send a chord / text / Escape to the OUTER sway with wtype; returns (ok, error text).  A failure is returned, never raised: the rows that depend on it fail, the gate goes on."""
    if ROUTE == 'kms':
        return send_input_keys(q, step, [('press', KEY_ESC), ('release', KEY_ESC)] if escape else chord_events(chord) if chord is not None else type_events(text))
    if TYPE_MODE == 'text':
        args = ['-k', 'Escape'] if escape else text_mode_args(chord, text)
    else:
        events = [('press', KEY_ESC), ('release', KEY_ESC)] if escape else chord_events(chord) if chord is not None else type_events(text)
        args = wtype_args(events)
    try:
        q.mgmt(step, sway_command(WTYPE, *args), 180)
        return True, ''
    except (common.Failure, subprocess.SubprocessError, OSError) as error:
        try:      # is the outer compositor still there?  its log tells why not
            diag = q.mgmt(step + '-sway-diag', 'pgrep -a sway; echo ---; tail -40 /tmp/sway.log; echo ---; dmesg | tail -8; echo ---; ls -la /var/run/lkl-desktop /var/crash 2>&1 | head -20', 60)
            q.emit(dict(kind='diagnostic', step=step + '-sway-diag', output=diag[-4000:]))
        except (common.Failure, subprocess.SubprocessError, OSError):
            pass
        return False, str(error)[-400:]


def start_keyboard_keepalive(q):
    """A wtype that only sleeps keeps a virtual keyboard on the outer seat: the seat has the keyboard capability (and KWin its wl_keyboard) before the first real key."""
    try:
        q.mgmt('b9-kbd-keepalive', 'pkill -x wtype; ' + f'nohup {sway_command(WTYPE, "-p", "F24", "-s", "3000000")} </dev/null >/tmp/wtype-keepalive.log 2>&1 & echo $! > /tmp/wtype-keepalive.pid; sleep 1; pgrep -x wtype')
    except (common.Failure, subprocess.SubprocessError, OSError) as error:
        q.emit(dict(kind='diagnostic', step='b9-kbd-keepalive-failed', error=str(error)[-600:]))      # the typing rows will say whether wtype works at all


# ---------------------------------------------------------------------------------------------------------------------------------------------------------------------------------
# the outer compositor's capture and the pixel test
# ---------------------------------------------------------------------------------------------------------------------------------------------------------------------------------
def capture(q, step, name, outside=None):
    """grim of the OUTER sway into /tmp/b9-NAME.ppm and ppm_regions' row about it (bands relative to the window when OUTSIDE, the empty screen's colour, is given); None when grim or the tool failed."""
    tail = f' --outside {int(outside)}' if outside is not None else ''
    try:
        out = q.mgmt(step, f'rm -f /tmp/b9-{name}.ppm; {sway_command(GRIM, "-t", "ppm", f"/tmp/b9-{name}.ppm")} && {REGIONS} /tmp/b9-{name}.ppm{tail}', 90)
    except (common.Failure, subprocess.SubprocessError, OSError) as error:
        q.emit(dict(kind='diagnostic', step=step + '-failed', error=str(error)[-600:]))
        return None
    rows = [json.loads(x) for x in out.splitlines() if x.startswith('{')]
    return rows[-1] if rows else None


def greeter_ocr(q, name, shot, rows=140, width=800, scale=3, psm=11):
    """OCR the left footer/menu of an outer screenshot; return text and pixel boxes in full-screen coordinates."""
    crop_width = min(width, shot['w'])
    crop_rows = min(rows, shot['h'])
    cmd = (f'pamcut -left=0 -top=-{crop_rows} -width={crop_width} -height={crop_rows} /tmp/b9-{name}.ppm '
           f'| pamscale -nomix -xscale={scale} -yscale={scale} '
           f'| tesseract stdin stdout -l eng --psm {psm} tsv 2>/dev/null')
    out = q.mgmt(f'b9-greeter-ocr-{name}', cmd, 120)
    words = []
    for line in out.splitlines():
        fields = line.split('\t')
        if len(fields) != 12 or not fields[0].isdigit() or not fields[11].strip():
            continue
        left, top, span_x, span_y = (int(value) for value in fields[6:10])
        words.append(dict(text=fields[11].strip(), x=left // scale, y=shot['h'] - crop_rows + top // scale,
                          w=max(1, span_x // scale), h=max(1, span_y // scale)))
    return words


def greeter_footer(q, name, shot):
    """Breeze's bottom-left button says which session SDDM will launch; read the screenshot, not the input command's exit status."""
    rows, width = min(90, shot['h']), min(320, shot['w'])
    return q.mgmt(f'b9-greeter-footer-{name}',
                  f'pamcut -left=0 -top=-{rows} -width={width} -height={rows} /tmp/b9-{name}.ppm '
                  '| pamscale -nomix -xscale=6 -yscale=6 | tesseract stdin stdout -l eng --psm 6 2>/dev/null', 120).strip()


def diff_captures(q, step, a, b):
    """{'diff_pixels', 'diff_big'} between two captures (None when the tool failed)."""
    try:
        out = q.mgmt(step, f'{REGIONS} --diff /tmp/b9-{a}.ppm /tmp/b9-{b}.ppm', 90)
    except (common.Failure, subprocess.SubprocessError, OSError):
        return None
    rows = [json.loads(x) for x in out.splitlines() if x.startswith('{')]
    return rows[-1] if rows else None


def rgb(value):
    return (value >> 16 & 255, value >> 8 & 255, value & 255)


def far(a, b, delta=PIXEL_COLOUR_DELTA):
    return max(abs(x - y) for x, y in zip(rgb(a), rgb(b))) >= delta


def pixel_test(stats, empty_background, wallpaper=None):
    """The outer capture shows the nested desktop: (ok, the individual tests).  Definition, from ppm_regions' bands (bbox = the nested window as the outer compositor shows it, found by its
    difference from the empty outer screen): not empty: >= 2 % of the pixels differ from the most common colour and >= 8 colours; a PANEL strip at the bottom of the window: its top edge is the
    strongest horizontal edge of the bottom 96 rows with a mean step >= 8 lying 24..120 rows above the window's bottom (translucent or opaque panels alike), or one colour covers >= 30 % of the
    band; the panel differs from the WALLPAPER band (rows 20-55 %, columns 10-90 % of the window): its dominant colour or its mean colour by >= 16 in some channel; a wallpaper is present: that band
    has >= 16 colours, or (a flat wallpaper) its dominant colour differs from the empty outer screen's.  WALLPAPER (the idle capture's wall band) replaces the band of a capture in which windows
    cover the middle."""
    if not stats or 'wall' not in stats or stats['wall']['pixels'] == 0:
        return False, dict(reason='no capture or no window in it')
    pixels = stats['w'] * stats['h']
    wall, panel = stats['wall'], stats['panel']
    reference = wall if wallpaper is None else wallpaper
    from_bottom = stats['bbox'][3] - panel.get('edge_row', 0)
    edge = panel.get('edge_x10', 0) >= PIXEL_EDGE_X10 and PIXEL_EDGE_ROWS[0] <= from_bottom <= PIXEL_EDGE_ROWS[1]
    tests = dict(
        not_empty=stats['other'] >= PIXEL_MIN_OTHER * pixels and stats['distinct'] >= PIXEL_MIN_DISTINCT,
        panel_strip=panel['pixels'] > 0 and (edge or panel['dom_pm'] >= PIXEL_PANEL_PM),
        panel_differs_from_wallpaper=far(panel['dom'], reference['dom']) or max(abs(a - b) for a, b in zip(panel['mean'], reference['mean'])) >= PIXEL_COLOUR_DELTA,
        wallpaper_present=(wallpaper is not None) or wall['distinct'] >= PIXEL_WALL_DISTINCT or (empty_background is not None and far(wall['dom'], empty_background)),
    )
    return all(tests.values()), dict(tests, edge_rows_above_bottom=from_bottom, edge_strength=panel.get('edge_x10', 0) / 10, panel_dom_permille=panel['dom_pm'])


# ---------------------------------------------------------------------------------------------------------------------------------------------------------------------------------
# the desktop gate
# ---------------------------------------------------------------------------------------------------------------------------------------------------------------------------------
def crash_diag(q, why):
    """After a session that died or a desktop that never came up: the session log tail, the apport reports, and a gdb backtrace of every unpacked core (gdb is installed on demand)."""
    out = q.gssh('b9-crash-diag-' + why, 'tail -60 /tmp/session.log; echo ---crash; ls -la /var/crash 2>&1; sudo -n journalctl --no-pager -b 2>&1 | grep -i "kwin\\|plasma\\|segfault\\|core dump" | tail -30', 120, required=False)
    q.emit(dict(kind='diagnostic', step='b9-crash-diag-' + why, output=out[-6000:]))
    if DISTRO_NAME != 'ubuntu':
        bt = q.gssh('b9-crash-backtrace-' + why, f'{DISTRO["install"]} {DISTRO["debug"]} >/dev/null 2>&1; sudo -n coredumpctl --no-pager list 2>&1 | tail -8; '
                    'for p in kwin_wayland plasmashell; do sudo -n coredumpctl --no-pager info $p 2>&1 | head -40; done', 600, required=False)
        q.emit(dict(kind='diagnostic', step='b9-crash-backtrace-' + why, output=bt[-8000:]))
        return
    bt = q.gssh('b9-crash-backtrace-' + why, 'sudo -n env DEBIAN_FRONTEND=noninteractive apt-get install -y gdb >/dev/null 2>&1; for f in /var/crash/*.crash; do [ -e "$f" ] || continue; echo "== $f"; '
                'sudo -n rm -rf /tmp/cr; sudo -n apport-unpack "$f" /tmp/cr 2>&1 | tail -2; ls /tmp/cr | head -20; exe=$(sudo -n cat /tmp/cr/ExecutablePath 2>/dev/null); '
                'if [ -f /tmp/cr/CoreDump ]; then sudo -n gdb -batch -ex "bt 25" -ex "info registers rip" -ex "x/4i \\$rip" "$exe" /tmp/cr/CoreDump 2>&1 | tail -45; else echo "no CoreDump in the report"; sudo -n grep -a -m3 "^Signal\\|^SignalName\\|^StacktraceTop" /tmp/cr/* 2>/dev/null; fi; done', 600, required=False)
    q.emit(dict(kind='diagnostic', step='b9-crash-backtrace-' + why, output=bt[-8000:]))


def lease_diag(q, tag, full=False):
    """The CPU-lease watchdog's view (max live hold so far, trips), and with FULL the fault-path counters (`snapshot ext-user`: fault_max_lease_cycles, fault_class_*, fault_mm_fault_cycles,
    fault_project_cycles, fault_major_*), the lease hold histogram / long-hold records (`snapshot cpu`) and the guest's reclaim counters (/proc/vmstat): what the CPU-lease owner asked for
    to root-cause a long hold.  Diagnostic only; every failure is recorded, never raised."""
    try:
        rows = q.control('b9-lease-' + tag, 'snapshot', 'lease', required=False)
        row = next((r for r in rows if r.get('kind') == 'lease'), {})
        q.emit(dict(kind='diagnostic', step='b9-lease-' + tag, trips=row.get('trips'), max_live_held_ms=row.get('max_live_held_ms'), threshold_ms=row.get('threshold_ms'), samples=row.get('samples'),
                    state=row.get('state')))
        if full:
            for kind in ('ext-user', 'cpu'):
                srows = q.control(f'b9-snap-{kind}-{tag}', 'snapshot', kind, required=False)
                q.emit(dict(kind='diagnostic', step=f'b9-snap-{kind}-{tag}', rows=json.dumps(srows)[:6000]))
            vm = q.gssh('b9-vmstat-' + tag, "grep -E '^(pgscan_direct|pgsteal_direct|allocstall_[a-z]+|compact_stall|pswpout|nr_dirty|nr_free_pages|nr_anon_pages|nr_file_pages) ' /proc/vmstat | tr '\\n' ' '", 30, required=False)
            q.emit(dict(kind='diagnostic', step='b9-vmstat-' + tag, output=vm[-800:]))
    except (common.Failure, subprocess.SubprocessError, OSError) as error:
        q.emit(dict(kind='diagnostic', step='b9-lease-' + tag + '-failed', error=str(error)[-300:]))


def phase_diag(q, tag):
    """After a phase: the bridge's counters (connections, rights, errors), the session log tail, the user's kwin unit state and the processes: what to read when the nested desktop vanished."""
    try:
        st = q.bridge('b9-bridge-' + tag, 'stats')
        q.emit(dict(kind='diagnostic', step='b9-bridge-' + tag, stats={k: v for k, v in st.items() if v not in (0, None, '')}))
    except (common.Failure, subprocess.SubprocessError, OSError) as error:
        q.emit(dict(kind='diagnostic', step='b9-bridge-' + tag + '-failed', error=str(error)[-300:]))
    out = q.gssh('b9-phase-' + tag, f'tail -25 /tmp/session.log; echo ---; ls /run/user/$(id -u {USER}) | head -20; echo ---; ps -u {USER} -o pid,etimes,args | grep -E "kwin|plasma|Xwayland|konsole" | grep -v grep | head; echo ---; '
                 f'sudo -n journalctl _UID=$(id -u {USER}) --no-pager -n 30 2>&1 | grep -iE "kwin|wayland|exit|terminat|killed|signal" | tail -15; sudo -n dmesg | tail -5; echo ---; coredumpctl list --no-pager 2>&1 | tail -6; ls -la /var/crash /var/lib/systemd/coredump 2>&1 | tail -8', 60, required=False)
    q.emit(dict(kind='diagnostic', step='b9-phase-' + tag, output=out[-3500:]))


def wait_desktop(q, sid, empty_background):
    """Bounded waits: kwin_wayland + plasmashell + the nested socket (B9_DESKTOP_WAIT), then panel + wallpaper in the outer capture (B9_PIXEL_WAIT).  Returns (pids, nested display, idle capture, idle test)."""
    start = time.monotonic()
    pids, nested = {}, ''
    while True:
        out = b9(q, 'b9-desktop-poll', 'procs', 'nested', limit=60)
        pids = proc_pids(out)
        lease_diag(q, 'desktop-poll')
        found = re.search(r'B9_NESTED display=(\S+)', out)
        nested = found.group(1) if found else ''
        if pids.get('kwin_wayland') and pids.get('plasmashell') and nested:
            break
        if time.monotonic() - start > DESKTOP_WAIT:
            tail = q.gssh('b9-desktop-timeout-journal', f'tail -60 /tmp/session.log; echo --- unit; sudo -n journalctl -u {cs.SESSION_UNIT} --no-pager 2>&1 | tail -30; echo --- user journal; '
                          f'sudo -n journalctl _UID=$(id -u {USER}) --no-pager 2>&1 | tail -60; echo --- procs; ps -u {USER} -o pid,etimes,rss,args | head -40; echo --- mem; free -m',
                          120, required=False)
            q.emit(dict(kind='diagnostic', step='b9-desktop-timeout-journal', output=tail[-5000:]))
            crash_diag(q, 'desktop-timeout')
            q.check('b9-desktop-up', False, dict(waited_s=int(time.monotonic() - start), pids=pids, nested=nested, session_log_tail=tail[-2500:]))
        time.sleep(15)
    q.emit(dict(kind='diagnostic', step='b9-desktop-processes-up', pids=pids, nested=nested, seconds_to_processes=int(time.monotonic() - start)))
    idle, idle_test = None, (False, {})
    pixel_start = time.monotonic()
    while True:
        idle = capture(q, 'shot-desktop-poll', 'idle', outside=empty_background)
        idle_test = pixel_test(idle, empty_background)
        q.emit(dict(kind='diagnostic', step='b9-desktop-pixel-poll', ok=idle_test[0], tests=idle_test[1], stats=idle))
        if idle_test[0] or time.monotonic() - pixel_start > PIXEL_WAIT:
            break
        time.sleep(15)
    lease_diag(q, 'after-desktop', full=True)
    q.check('b9-desktop-up', True, dict(pids=pids, nested=nested, seconds_to_pixels=int(time.monotonic() - start), pixel_ok=idle_test[0]))
    return pids, nested, idle, idle_test


def kwin_active_window(q, tag):
    """Diagnostic: which window has the keyboard focus (a KWin script prints the active window and the stacking order into the journal)."""
    script = ("var w=workspace.windowList().map(function(x){return (x===workspace.activeWindow?'*':'')+x.resourceClass+':'+x.caption;}).join(' | ');"
              "print('B14ACTIVE '+(workspace.activeWindow?workspace.activeWindow.resourceClass+':'+workspace.activeWindow.caption:'none')+' ALL '+w);")
    out = q.as_user(f'b14-active-{tag}', f"printf '%s' {shlex.quote(script)} > /tmp/b14-active.js; "
                    "id=$(qdbus6 org.kde.KWin /Scripting org.kde.kwin.Scripting.loadScript /tmp/b14-active.js b14active 2>&1 | tail -1); "
                    "qdbus6 org.kde.KWin /Scripting/Script$id org.kde.kwin.Script.run >/dev/null 2>&1; sleep 2; "
                    "journalctl --user --no-pager -n 40 2>/dev/null | grep -a B14ACTIVE | tail -1; qdbus6 org.kde.KWin /Scripting org.kde.kwin.Scripting.unloadScript b14active >/dev/null 2>&1", 60, required=False)
    q.emit(dict(kind='diagnostic', step=f'b14-active-{tag}', output=out[-900:]))
    return out


def kwin_focus_terminal(q):
    """B14: put the keyboard focus on the terminal through KWin's own scripting API (workspace.activeWindow), the way a user clicks it: the stock SteamOS desktop keeps vkcube active despite the b9 no-focus rule."""
    # the load windows (vkcube, es2gears) stay above the terminal: a window that is fully covered gets no frame callbacks and its client stalls, which the load's 600-frame batches would count as a hang
    script = ("var l=workspace.windowList();var t=null;for(var i=0;i<l.length;i++){var c=l[i].resourceClass.toLowerCase();if(c.indexOf('vkcube')>=0||c.indexOf('gears')>=0){l[i].keepAbove=true;}"
              "else if(c.indexOf('%s')>=0){t=l[i];}}if(t){workspace.activeWindow=t;}" % TERM_APP)
    q.as_user('b14-focus-terminal', f"printf '%s' {shlex.quote(script)} > /tmp/b14-focus.js; "
              "id=$(qdbus6 org.kde.KWin /Scripting org.kde.kwin.Scripting.loadScript /tmp/b14-focus.js b14focus 2>&1 | tail -1); "
              "qdbus6 org.kde.KWin /Scripting/Script$id org.kde.kwin.Script.run >/dev/null 2>&1; sleep 1; qdbus6 org.kde.KWin /Scripting org.kde.kwin.Scripting.unloadScript b14focus >/dev/null 2>&1", 60, required=False)


def launch_app(q, app, tag):
    """Start APP through KRunner by typing on the OUTER compositor (each chord of B9_KRUNNER_KEYS in turn); when no chord works, start it as a user unit with the session's environment.
    Returns what happened: keys_ok (a NEW process appeared after the keys), method, attempts."""
    attempts = []
    before = pids_of(q, f'b9-{tag}-pids-before', app)
    for chord in KRUNNER_KEYS:
        ok1, e1 = send_keys(q, f'b9-{tag}-krunner-open', chord=chord)
        wait_process(q, f'b9-{tag}-krunner-wait', 'krunner', 45)          # the first use starts the krunner process (software GL: slow)
        time.sleep(KRUNNER_OPEN_S)
        ok2, e2 = send_keys(q, f'b9-{tag}-krunner-type', text=app)
        time.sleep(KRUNNER_MATCH_S)
        ok3, e3 = send_keys(q, f'b9-{tag}-krunner-run', text='\n')
        appeared = wait_new_process(q, f'b9-{tag}-wait', app, before, 75 if ok1 and ok2 and ok3 else 5)
        attempts.append(dict(chord=chord, sent=[ok1, ok2, ok3], errors=[e for e in (e1, e2, e3) if e], appeared=appeared))
        if appeared:
            return dict(keys_ok=True, method=f'krunner:{chord}', attempts=attempts)
        send_keys(q, f'b9-{tag}-krunner-dismiss', escape=True)
        time.sleep(1.0)
    out = b9(q, f'b9-{tag}-fallback-launch', f'launch {app} {app}', limit=90)
    appeared = wait_new_process(q, f'b9-{tag}-fallback-wait', app, before, 90)
    return dict(keys_ok=False, method='systemd-run --user (fallback)', fallback_appeared=appeared, attempts=attempts, launch=out[-400:])


def wait_process(q, step, name, limit):
    """True when a process called NAME of the session user exists within LIMIT seconds."""
    return wait_new_process(q, step, name, set(), limit)


def wait_new_process(q, step, name, before, limit):
    deadline = time.monotonic() + limit
    while True:
        now = pids_of(q, step, name)
        if now - before:
            return True
        if time.monotonic() >= deadline:
            return False
        time.sleep(4)


def read_typed(q, step, path, limit=30):
    """The file the typed command writes (polled: the shell runs it when Return arrives)."""
    deadline = time.monotonic() + limit
    while True:
        out = q.gssh(step, f'cat {path} 2>&1', 30, required=False).strip()
        if out.startswith('LKLB9') or time.monotonic() >= deadline:
            return out
        time.sleep(3)


def wait_window(q, tag, before, timeout_s):
    """Software-rendered Plasma maps a new window slowly: poll the OUTER capture until it differs from BEFORE by PIXEL_WINDOW_DIFF pixels (or TIMEOUT_S); returns the last diff row."""
    end = time.monotonic() + timeout_s
    diff = None
    while True:
        capture(q, f'shot-poll-{tag}', f'poll-{tag}')
        diff = diff_captures(q, f'b9-{tag}-poll-diff', before, f'poll-{tag}')
        if (diff and diff.get('diff_pixels', 0) >= PIXEL_WINDOW_DIFF) or time.monotonic() > end:
            return diff
        time.sleep(8.0)


def konsole_proof(q, empty_background):
    """Konsole by typing, then the typed command's proof; the outer captures before and after.  Returns the evidence."""
    q.gssh('b9-typed-clean', f'rm -f {TYPED_FILE}', 30, required=False)
    capture(q, 'shot-before-konsole', 'before-konsole', outside=empty_background)
    launch = launch_app(q, TERM_APP, 'konsole')
    wait_window(q, 'konsole', 'before-konsole', APP_WINDOW_WAIT)       # the window maps (slowly, software rendering) and takes the keyboard focus
    time.sleep(3.0)
    ok, error = send_keys(q, 'b9-konsole-type', text=TYPED_TEXT + '\n')
    typed = read_typed(q, 'b9-konsole-typed-read', TYPED_FILE)
    time.sleep(2.0)
    after = capture(q, 'shot-after-konsole', 'konsole', outside=empty_background)
    change = diff_captures(q, 'b9-konsole-diff', 'before-konsole', 'konsole')
    return dict(launch=launch, type_sent=ok, type_error=error, typed=typed, stats=after, diff=change)


PASTE_BYTES = int(os.environ.get('B9_PASTE_BYTES', '1200000'))


def outer_paste_round(q, tag, mode):
    """One clipboard exchange both ways against the OUTER compositor (sway: FreeBSD wl-copy/wl-paste) from a Wayland client of the guest: MODE `direct` = a guest wl-copy/wl-paste connected to
    the bridge socket itself (the bridge's pipe relays carry the data both ways: wl_data_offer.receive with a Linux pipe, wl_data_source.send with a FreeBSD pipe), MODE `nested` = the same
    through the nested KWin 5.27 (diagnostic only: KWin 5.27's nested Wayland backend does not mirror the outer selection).  Returns (outer_to_guest_ok, guest_to_outer_ok, evidence)."""
    out_file = f'/tmp/b9-paste-out-{tag}.txt'
    gen = q.mgmt(f'b9-paste-{tag}-gen', f'head -c {PASTE_BYTES * 3 // 4 + 16} /dev/random | b64encode -r - | tr -d "\\n" | head -c {PASTE_BYTES} > {out_file}; sha256 -q {out_file}; wc -c < {out_file}', 120)
    sha_out = next((x for x in str(gen).split() if re.fullmatch(r'[0-9a-f]{64}', x)), '')
    try:
        q.mgmt(f'b9-paste-{tag}-outer-copy', sway_command('/bin/sh', '-c', f'/usr/local/bin/wl-copy < {out_file} > /tmp/b9-wl-copy-{tag}.log 2>&1 & echo started'), 60)         # wl-copy forks and keeps its output open while it owns the selection
        copy_ok = True
    except (common.Failure, subprocess.SubprocessError, OSError) as error:
        copy_ok = False
        q.emit(dict(kind='diagnostic', step=f'b9-paste-{tag}-outer-copy-failed', error=str(error)[-300:]))
    time.sleep(4.0)
    got = b9(q, f'b9-paste-{tag}-get', f'paste-get {mode}', limit=180)
    m = re.search(r'B9_PASTE get mode=\S+ rc=(\d+) bytes=(\d+) sha=([0-9a-f]{64})', got)
    o2g = bool(copy_ok and sha_out and m and m.group(1) == '0' and int(m.group(2)) == PASTE_BYTES and m.group(3) == sha_out)
    setr = b9(q, f'b9-paste-{tag}-set', f'paste-set {PASTE_BYTES} {mode}', limit=180)
    sm = re.search(r'B9_PASTE set mode=\S+ rc=(\d+) bytes=(\d+) sha=([0-9a-f]{64})', setr)
    time.sleep(4.0)
    try:
        back = q.mgmt(f'b9-paste-{tag}-outer-paste', sway_command('/bin/sh', '-c', f'timeout 90 /usr/local/bin/wl-paste --no-newline > /tmp/b9-paste-back-{tag}.txt; echo rc=$?; sha256 -q /tmp/b9-paste-back-{tag}.txt; wc -c < /tmp/b9-paste-back-{tag}.txt'), 150)
    except (common.Failure, subprocess.SubprocessError, OSError) as error:
        back = f'FAILED {error}'
    toks = str(back).split()
    sha_back = next((x for x in toks if re.fullmatch(r'[0-9a-f]{64}', x)), '')
    g2o = bool(sm and sm.group(1) == '0' and sha_back and sha_back == sm.group(3) and str(PASTE_BYTES) in toks)
    q.emit(dict(kind='diagnostic', step=f'b9-paste-{tag}', mode=mode, expected_sha=sha_out, got=got[-500:], set=setr[-400:], back=str(back)[-300:], outer_to_guest=o2g, guest_to_outer=g2o))
    return o2g, g2o


def paste_proof(q, before_stats):
    """Clipboard through the bridge's pipe relays, byte-exact both ways, with a real outer compositor; the nested KWin round is a diagnostic."""
    o2g, g2o = outer_paste_round(q, 'direct', 'direct')
    nested = outer_paste_round(q, 'nested', 'nested')
    after = q.bridge('b9-bridge-after-paste', 'stats')
    return dict(o2g=o2g, g2o=g2o, nested=nested, before=before_stats, after=after)


def audio_route(q):
    """B7's default-route audio check on the nested Plasma session's PipeWire/WirePlumber: the sink, the volume, the playback through the DEFAULT route, the capture on the FreeBSD null sink's monitor."""
    q.as_user('b9-pipewire-start', 'systemctl --user daemon-reload; systemctl --user start pipewire.socket pipewire-pulse.socket; systemctl --user start pipewire.service wireplumber.service pipewire-pulse.service; sleep 3; '
              'systemctl --user is-active pipewire wireplumber pipewire-pulse; journalctl --user -u wireplumber -u pipewire --no-pager 2>&1 | tail -15', 120, required=False)
    wp = ''
    for attempt in range(8):
        wp = q.as_user(f'b9-wpctl-{attempt}', 'wpctl status 2>&1', 60, required=False)
        if 'Sinks:' in wp and 'SoundCard' in wp or 'VirtIO' in wp:
            break
        time.sleep(5)
    q.emit(dict(kind='diagnostic', step='b9-wpctl', output=wp[-3000:]))
    insp = q.as_user('b9-default-sink-inspect', 'wpctl inspect @DEFAULT_AUDIO_SINK@ 2>&1 | grep -i "node.name\\|alsa.card_name\\|device.name\\|api.alsa.path\\|media.class"', 60, required=False)
    q.emit(dict(kind='diagnostic', step='b9-default-sink-inspect', output=insp[-1200:]))
    # the default route's volume is the distribution's (0.40 cubic): a bit-exact check needs unity gain, set the way the desktop's mixer would
    q.as_user('b9-unity-volume', 'wpctl set-mute @DEFAULT_AUDIO_SINK@ 0; wpctl set-volume @DEFAULT_AUDIO_SINK@ 1.0; wpctl get-volume @DEFAULT_AUDIO_SINK@', 60, required=False)
    before = q.snd('b9-route-snd-before')
    q.mgmt('capture-start-b9-route', snd.pa_capture_start('cap-b9-route'))
    out = q.as_user('b9-pw-play', 'pw-play /tmp/tone.wav 2>&1; echo RC=$?', 120, required=False)
    after = q.snd('b9-route-snd-after')
    q.emit(dict(kind='diagnostic', step='b9-route-snd-stats', before={k: v for k, v in before.items() if isinstance(v, (int, float))}, after={k: v for k, v in after.items() if isinstance(v, (int, float))}))
    q.as_user('b9-route-diag', 'cat /proc/asound/card0/pcm0p/sub0/status /proc/asound/card0/pcm0p/sub0/hw_params 2>&1 | head -30; wpctl status 2>&1 | sed -n 1,30p; '
              'journalctl --user -u pipewire -u wireplumber --no-pager 2>&1 | grep -iv "libcamera\\|bluez\\|jack" | tail -15', 120, required=False)
    q.mgmt('capture-stop-b9-route', snd.pa_capture_stop('cap-b9-route'))
    strict = q.check_tone_file('capture-check-b9-route', '/tmp/cap-b9-route.raw')
    approx_out = q.run('capture-approx-b9-route', f'{snd.PEER} --check-tone /tmp/cap-b9-route.raw --approx --frames {snd.TONE_FRAMES}', required=False)
    rows = snd.parse_rows(approx_out.get('stdout', ''), 'pa_peer')
    approx = rows[-1] if rows else {}
    q.emit(dict(kind='diagnostic', step='b9-default-route-exact', exact=strict.get('ok') is True, max_abs_diff=approx.get('max_abs_diff'), mean_abs_diff=approx.get('mean_abs_diff'), approx=approx))
    return dict(sink=('virtio' in insp.lower() and 'Audio/Sink' in insp and 'Dummy' not in insp, insp[-1200:]), played=('RC=0' in out, out[-600:]),
                tone=(approx.get('ok') is True and approx.get('exact_frames', 0) >= 0.97 * snd.TONE_FRAMES, dict(approx=approx, strict=strict)))


def load_phase(q, base_pids, empty_background):
    """B9_LOAD_MIN minutes under load: vkcube + es2gears_wayland + a pw-play loop (transient user units) and periodic typing into a Konsole from the FreeBSD side.  Returns the evidence."""
    seconds = int(LOAD_MIN * 60)
    q.gssh('b9-load-konsole-stop', f'pkill -u {USER} -x {TERM_APP}; sleep 2; true', 30, required=False)
    q.gssh('b9-load-typed-clean', f'rm -f {LOAD_TYPED_FILE}', 30, required=False)
    started = b9(q, 'b9-load-start', f'load-start {seconds}', limit=120, B9_LOAD_DIR='/tmp/b9-load')
    q.emit(dict(kind='diagnostic', step='b9-load-start', output=started[-1500:]))
    time.sleep(20.0)
    konsole = launch_app(q, TERM_APP, 'load-konsole')
    wait_process(q, 'b9-load-konsole-proc', TERM_APP, 120)
    time.sleep(30.0)                         # software-rendered Plasma under load maps the window slowly
    ticks, shots, attempts = [], [], 0
    end = time.monotonic() + seconds
    tick = 0
    while time.monotonic() < end:
        tick += 1
        status = b9(q, f'b9-load-tick-{tick}', 'procs', 'load-status', 'mem', limit=90)
        pids = proc_pids(status)
        units = re.search(r'B9_LOAD units: (.*)', status)
        ticks.append(dict(tick=tick, kwin=pids.get('kwin_wayland'), plasmashell=pids.get('plasmashell'), units=units.group(1).strip() if units else None,
                          oom=(re.search(r'B9_MEM oom_lines=(\d+)', status) or [None, None])[1]))
        if STOCK:
            kwin_focus_terminal(q)
            q.emit(dict(kind='diagnostic', step=f'b14-load-vk-{tick}', output=q.gssh(f'b14-load-vk-{tick}', 'wc -l < /tmp/b9-load/vkcube.rc; tail -1 /tmp/b9-load/vkcube.rc; ps -o pid,etimes,stat,wchan:20,args -C vkcube | tail -2 | cut -c1-120', 30, required=False)[-300:]))
        ok, _ = send_keys(q, f'b9-load-type-{tick}', text=f'echo LKLB9T{tick} >> {LOAD_TYPED_FILE}\n')
        attempts += 1
        if tick == 2 and STOCK:
            kwin_active_window(q, 'load-tick2')
        if tick == 2 and os.environ.get('B14_HOLD_LOAD'):      # interactive debugging aid (off by default): stop here, load running, until the file appears
            q.gssh('b14-hold-load-state', f'cat {LOAD_TYPED_FILE} 2>&1 | tail -3; ps -u {USER} -o pid,etimes,args | grep -E "konsole|ptyxis|steam|vkcube|gears|plasmashell|kwin" | grep -v grep | cut -c1-160', 60, required=False)
            wait_end = time.monotonic() + 3600
            while time.monotonic() < wait_end and not os.path.exists(os.environ['B14_HOLD_LOAD']):
                time.sleep(5)
        if tick % 2 == 0:
            shot = capture(q, f'b9-load-shot-{tick}', f'load{tick}', outside=empty_background)
            shots.append(dict(tick=tick, other=shot and shot.get('other'), hash=shot and shot.get('hash')))
        time.sleep(max(1.0, min(LOAD_TICK, end - time.monotonic())))
    final = b9(q, 'b9-load-stop', 'procs', 'load-stop', 'mem', limit=120)
    typed = q.gssh('b9-load-typed-read', f'cat {LOAD_TYPED_FILE} 2>&1; echo; wc -l < {LOAD_TYPED_FILE} 2>/dev/null || echo 0', 30, required=False)
    tail = [line.strip() for line in typed.splitlines() if line.strip()]
    typed_count = int(tail[-1]) if tail and tail[-1].isdigit() else 0
    return dict(seconds=seconds, konsole=konsole, ticks=ticks, shots=shots, type_attempts=attempts, final=final[-2500:], typed=typed[-800:], final_pids=proc_pids(final), typed_count=typed_count,
                result=re.search(r'B9_LOAD_RESULT (.*)', final), base_pids=base_pids)


def start_kms_greeter(q):
    q.gssh('b9-kms-user', f'echo {USER}:{KMS_PASSWORD} | sudo -n chpasswd; sudo -n usermod -aG video,render,input,audio {USER}; sudo -n rm -f /etc/sddm.conf.d/lkl-autologin.conf; '
           'sudo -n systemctl set-default graphical.target; sudo -n systemctl unmask sddm.service; sudo -n systemctl enable sddm.service; sudo -n systemctl restart sddm.service --no-block; sleep 2; systemctl is-active sddm', 120, required=False)
    deadline = time.monotonic() + 240
    while time.monotonic() < deadline:
        if q.gssh('b9-kms-greeter-wait', "pgrep -f 'sddm-greeter' >/dev/null && echo greeter", 30, required=False).strip():
            time.sleep(10.0)
            return True
        time.sleep(4)
    return False


def kms_login(q):
    """Route K: start the distribution's SDDM on the scanout, wait for its greeter, type the user's password through the core's virtio-input keyboard, and wait for the user's session on seat0
    (kwin_wayland + plasmashell).  Returns the logind session id ('' when none appeared in time).
    B14 stock distributions: their display manager autologins as shipped; SteamOS boots into gaming mode, so its OWN switch (steamos-session-select, steamosctl) selects Plasma desktop mode."""
    if STOCK:
        if DISTRO_NAME == 'steamos':
            out = q.gssh('b14-session-select', 'for i in $(seq 1 90); do systemctl is-active --quiet steamos-manager && break; sleep 2; done; systemctl is-active steamos-manager; timeout 90 steamosctl set-default-login-mode desktop 2>&1; echo rc=$?; timeout 90 steamosctl set-default-desktop-session plasma.desktop 2>&1; echo rc=$?; cat /etc/sddm.conf.d/zz-steamos-autologin.conf; systemctl is-active sddm', 420, required=False)      # steamosctl: the vendor's own login-mode switch (what steamos-session-select calls), as the deck user
            q.emit(dict(kind='diagnostic', step='b14-session-select', output=out[-500:]))
        if os.environ.get('K5_CMDLINE_EXTRA', '').find('multi-user.target') >= 0:      # the controller booted to multi-user (no autologin session yet): its desktop-mode run starts the display manager now
            q.gssh('b14-start-sddm', 'sudo -n systemctl restart sddm --no-block; sleep 3; systemctl is-active sddm', 120, required=False)
        deadline = time.monotonic() + 420
        while time.monotonic() < deadline:
            sid = q.gssh('b9-kms-session-wait', f"loginctl list-sessions --no-legend | awk '$3==\"{USER}\" && $4==\"seat0\"{{print $1}}' | sort -n | tail -1; pgrep -u {USER} -x plasmashell >/dev/null && echo UP", 30, required=False)
            lines = sid.split()
            if lines and lines[-1] == 'UP' and len(lines) >= 2:
                return lines[0]
            time.sleep(5)
        return ''
    if not start_kms_greeter(q):
        return ''
    if DISTRO_NAME == 'ubuntu':
        # OCR tools run only on the FreeBSD host.  Use actual screenshot
        # dimensions and the visible SDDM menu; never infer success merely
        # from a virtio-input command's return code.
        q.mgmt('b9-greeter-ocr-tools', 'env ASSUME_ALWAYS_YES=yes pkg install -y netpbm tesseract tesseract-data', 900)
    shot = capture(q, 'shot-greeter', 'greeter')
    if DISTRO_NAME == 'ubuntu':
        session_files = q.gssh('b9-kms-greeter-sessions', "find /usr/share/wayland-sessions -maxdepth 1 -name '*.desktop' -printf '%f\\n' | sort", 30, required=False).splitlines()
        initial = greeter_footer(q, 'greeter', shot) if shot else ''
        selected, menu_words, footer = 'Desktop Session: Plasma (Wayland)' in initial, [], initial
        if shot and not selected and 'plasmawayland.desktop' in session_files:
            words = greeter_ocr(q, 'greeter', shot)
            button = next((word for word in words if word['text'].startswith('Session:') and word['y'] > shot['h'] * 0.8), None)
            if button:
                opened, error = send_input_tablet_click(q, 'b9-kms-session-menu', button['x'] + button['w'] // 2,
                                                         button['y'] + button['h'] // 2, shot['w'], shot['h'])
                menu = capture(q, 'shot-greeter-menu', 'greeter-menu') if opened else None
                if menu:
                    menu_words = greeter_ocr(q, 'greeter-menu', menu, rows=90, width=320, scale=6, psm=6)
                    x11 = next((word for word in menu_words if word['text'] == '(X11)'), None)
                    if x11:
                        clicked, error = send_input_tablet_click(q, 'b9-kms-session-choice', x11['x'],
                                                                   x11['y'] + x11['h'] + 12, menu['w'], menu['h'])
                        if clicked:
                            chosen = capture(q, 'shot-greeter-session-selected', 'greeter-session-selected')
                            footer = greeter_footer(q, 'greeter-session-selected', chosen) if chosen else ''
                            selected = 'Desktop Session: Plasma (Wayland)' in footer
        q.check('b9-kms-greeter-session-selected', selected and 'plasmawayland.desktop' in session_files,
                dict(initial=initial, menu_words=menu_words, selected_footer=footer, installed=session_files))
        time.sleep(2)
    ok, error = send_input_keys(q, 'b9-kms-login-type', type_events(KMS_PASSWORD + '\n'))
    q.emit(dict(kind='diagnostic', step='b9-kms-login', typed=ok, error=error))
    deadline = time.monotonic() + 300
    sid = ''
    while time.monotonic() < deadline:
        sid = q.gssh('b9-kms-session-wait', f"loginctl list-sessions --no-legend | awk '$3==\"{USER}\" && $4==\"seat0\"{{print $1}}' | sort -n | tail -1; pgrep -u {USER} -x plasmashell >/dev/null && echo UP", 30, required=False)
        lines = sid.split()
        if lines and lines[-1] == 'UP' and len(lines) >= 2:
            return lines[0]
        time.sleep(5)
    return ''


def stock_bootstrap(q):
    """B14: the harness user's passwordless sudo, the one thing cloud-init's default user has and the stock immutable images do not: written through the user's own password into /etc
    (the overlay upper / deployment etc: data, not the OS image).  Everything else about the distribution stays as shipped."""
    q.gssh('stock-sudo', f"printf '%s\\n' {shlex.quote(STOCK_PASSWORD)} | sudo -S -p '' sh -c 'echo \"{USER} ALL=(ALL) NOPASSWD: ALL\" > /etc/sudoers.d/zzz-lkl-harness && chmod 440 /etc/sudoers.d/zzz-lkl-harness'; sudo -k; sudo -n true && echo NOPASS", 60)
    if DISTRO_NAME == 'steamos':      # steamosctl (the vendor's login-mode switch) talks to the per-user steamos-manager, which opens /dev/uinput: logind's seat ACL gives that to a seat0 session's user, an ssh login has none
        q.gssh('stock-uinput-acl', f"sudo -n sh -c 'setfacl -m u:{USER}:rw /dev/uinput || chmod 666 /dev/uinput'; ls -l /dev/uinput; systemctl --user stop steamos-manager.service 2>&1 | tail -1", 60, required=False)


def clip_stock_proof(q):
    """B14: the in-session clipboard on an image that does not ship wl-clipboard (stock SteamOS): Klipper (the session's clipboard owner, a Qt Wayland client) takes TEXT through its own D-Bus interface, a freshly launched
    terminal PASTES it with its own paste chord typed through the core's keyboard into `cat > FILE`: the text crosses KWin's data-device between two Wayland clients.  Returns the guest script's line format."""
    text = f'LKLB9CLIP{int(time.time()) % 100000}'
    path = '/tmp/b9-clip-paste.txt'
    q.gssh('b9-clip-rm', f'rm -f {path}', 30, required=False)
    launch = launch_app(q, TERM_APP, 'clip-term')
    wait_process(q, 'b9-clip-term-proc', TERM_APP, 90)
    time.sleep(8.0)
    q.as_user('b9-clip-set', f"(command -v qdbus6 || command -v qdbus) >/dev/null && $(command -v qdbus6 || command -v qdbus) org.kde.klipper /klipper org.kde.klipper.klipper.setClipboardContents {text}; sleep 1", 60, required=False)
    ok1, e1 = send_keys(q, 'b9-clip-cat', text=f'cat > {path}\n')
    time.sleep(2.0)
    ok2, e2 = send_keys(q, 'b9-clip-paste', chord='ctrl+shift+v')
    time.sleep(2.0)
    ok3, e3 = send_keys(q, 'b9-clip-eol', text='\n')
    ok4, e4 = send_keys(q, 'b9-clip-eof', chord='ctrl+d')
    time.sleep(2.0)
    got = q.gssh('b9-clip-read', f'cat {path} 2>&1', 30, required=False).strip()
    q.gssh('b9-clip-term-stop', f'pkill -u {USER} -x {TERM_APP}; true', 30, required=False)
    line = f'B9_CLIP stock klipper_to_{TERM_APP}_paste text={text} got=[{got}] keys={[ok1, ok2, ok3, ok4]} err={[e for e in (e1, e2, e3, e4) if e]} launch={launch.get("method")}\n'
    return line + ('B9_CLIP ok\n' if text in got else 'B9_CLIP FAIL\n')


GAMING_PROCS = ('gamescope', 'steam', 'steamwebhelper')      # matched with pgrep -f on the command line (gamescope's comm is not 'gamescope')
GAMING_PATTERN = {'gamescope': '^gamescope ', 'steam': 'steam.sh|ubuntu12_32/steam ', 'steamwebhelper': 'steamwebhelper'}
GAMING_MIN = float(os.environ.get('B14_GAMING_MIN', '3'))


def gaming_session(q, step):
    """Wait for the stock autologin on seat0 (also after the same-disk cold reboot)."""
    deadline = time.monotonic() + int(os.environ.get('B14_GAMING_WAIT', '900'))
    sid, out = '', ''
    while time.monotonic() < deadline:
        out = q.gssh(step, f"loginctl list-sessions --no-legend | awk '$3==\"{USER}\" && $4==\"seat0\"{{print $1}}' | tail -1; {''.join(f"pgrep -u {USER} -f '{GAMING_PATTERN[p]}' >/dev/null && echo UP-{p}; " for p in GAMING_PROCS)}", 90, required=False)
        lines = out.split()
        if lines and not lines[0].startswith('UP-') and 'UP-gamescope' in lines and 'UP-steam' in lines:
            sid = lines[0]
            break
        time.sleep(10)
    return sid, out


def gaming_reboot_same_disk(q):
    """An orderly Linux poweroff then HALT/RESET/BOOT with the exact original BOOT command and private disk."""
    q.gssh('b14-gaming-first-poweroff', 'sudo -n systemctl poweroff', 60, required=False)
    exited, last = False, []
    deadline = time.monotonic() + 240
    while time.monotonic() < deadline:
        last = q.control('b14-gaming-first-pid1-exits', 'snapshot', 'core', required=False)
        if any(int(row.get('proc_pid1_exits') or 0) > 0 for row in last):
            exited = True
            break
        time.sleep(5)
    q.check('b14-gaming-first-pid1-exited', exited, last)
    q.run('b14-gaming-first-halt', f'{q.ctl_path} halt', 180)
    q.run('b14-gaming-core-reset', f'{q.ctl_path} reset', 120)
    q.run('b14-gaming-second-boot', q.reboot_command, 300)
    add = q.bridge('b14-gaming-readd-wayland', 'add', '--dir', cb.SERVER_DIR, '--name', 'wayland-0',
                   '--guest', cs.BRIDGE_GUEST, '--mode', '0666', '--max-conn', '16')
    q.check('b14-gaming-reboot-bridge', add.get('eps_live') == 1, add)
    q.wait_ssh()
    q.check('b14-gaming-reboot-same-disk', q.core_alive('b14-gaming-second-core-state'),
            dict(disk=q.work + '/scratch.ext4', boot_command=q.reboot_command))


def gaming_gate(q):
    """B14: a stock distribution's OWN gaming mode as shipped (SteamOS: sddm autologin into the gamescope-session, Steam's gamepad UI) on the core's KMS scanout (route K).  Nothing is installed or configured;
    the controller only boots the image, starts the outer compositor and watches: the session appears on seat0, gamescope + Steam + steamwebhelper run, the scanout shows a non-empty frame, they stay up for
    B14_GAMING_MIN minutes with the guest responsive, logout leaves no processes and no counters behind."""
    SESSION.clear()
    q.wait_ssh()
    if STOCK:
        stock_bootstrap(q)
    q.grow_root()
    base_bridge = q.bridge('baseline-bridge', 'stats')
    q.status('baseline')
    q.snd('baseline-snd')
    q.control('baseline-gpu', 'gpu', 'stats')
    q.native_server_dir_setup()
    q.run('install-sway-grim-wtype', 'env ASSUME_ALWAYS_YES=yes pkg install -y sway grim wtype wl-clipboard', 900)
    add = q.bridge('add-wayland', 'add', '--dir', cb.SERVER_DIR, '--name', 'wayland-0', '--guest', cs.BRIDGE_GUEST, '--mode', '0666', '--max-conn', '16')
    q.check('b9-endpoint-added', add.get('eps_live') == 1, add)
    time.sleep(2.0)
    cb.start_sway(q, 'sway-start')
    empty = capture(q, 'shot-gaming-empty', 'gaming-empty')
    empty_background = empty['background'] if empty else 0
    if os.environ.get('K5_CMDLINE_EXTRA', '').find('multi-user.target') >= 0:      # booted to multi-user so the outer compositor exists before the DRM master starts: the display manager (stock autologin into gamescope-session) starts now
        q.gssh('b14-start-sddm', 'sudo -n systemctl restart sddm --no-block; sleep 3; systemctl is-active sddm', 120, required=False)
    # --- the session: gamescope and Steam come up by themselves (autologin) ---
    sid, wait_out = gaming_session(q, 'b14-gaming-wait')
    verdict(q, 'b14-gaming-session', bool(sid), wait_out[-400:])
    time.sleep(60.0)
    procs = q.gssh('b14-gaming-procs', ''.join(f"echo {p}=$(pgrep -u {USER} -f '{GAMING_PATTERN[p]}' | tr '\\n' ,); " for p in GAMING_PROCS) + f'ps -u {USER} -o pid,etimes,args | grep -E "gamescope|steam" | grep -v grep | head -8 | cut -c1-200', 90, required=False)
    verdict(q, 'b14-gaming-processes', all(re.search(rf'^{p}=\d', procs, re.M) for p in GAMING_PROCS), procs[-900:])
    bootstrap_wait = int(os.environ.get('B14_STEAM_BOOTSTRAP_WAIT', '3600'))
    if DISTRO_NAME == 'steamos':
        # Stock OOBE launches Steam with -skipinitialbootstrap: the first boot
        # stages its update for the next boot.  Cold boot the exact same
        # private disk rather than judging the first boot's black scanout.
        staged_log, downloaded = '', False
        staged_deadline = time.monotonic() + bootstrap_wait
        while time.monotonic() < staged_deadline:
            staged_log = q.gssh('b14-gaming-stage-status',
                'log="$HOME/.local/share/Steam/logs/bootstrap_log.txt"; test -f "$log" && tail -25 "$log" || true',
                60, required=False)
            if 'Download complete.' in staged_log:
                downloaded = True
                break
            time.sleep(30)
        staged_package = q.gssh('b14-gaming-staged-package',
            'du -sk "$HOME/.local/share/Steam/package" 2>/dev/null | cut -f1', 60, required=False).strip()
        staged_kib = int(staged_package) if staged_package.isdigit() else 0
        verdict(q, 'b14-gaming-staged-update', downloaded and staged_kib >= 400000,
                dict(log=staged_log[-900:], package_kib=staged_kib))
        if downloaded and staged_kib >= 400000:
            gaming_reboot_same_disk(q)
            if 'multi-user.target' in os.environ.get('K5_CMDLINE_EXTRA', ''):
                q.gssh('b14-gaming-second-start-sddm',
                       'sudo -n systemctl restart sddm --no-block; sleep 3; systemctl is-active sddm',
                       120, required=False)
            sid, wait_out = gaming_session(q, 'b14-gaming-second-session-wait')
            verdict(q, 'b14-gaming-post-reboot-session', bool(sid), wait_out[-400:])
            post = q.gssh('b14-gaming-post-reboot-package',
                'printf "SIZE="; du -sk "$HOME/.local/share/Steam/package" 2>/dev/null | cut -f1; '
                'tail -8 "$HOME/.local/share/Steam/logs/bootstrap_log.txt" 2>/dev/null; '
                'tail -5 "$HOME/.local/share/Steam/logs/steamui_update.txt" 2>/dev/null',
                60, required=False)
            size = re.search(r'^SIZE=(\d+)', post, re.M)
            post_kib = int(size.group(1)) if size else 0
            q.emit(dict(kind='diagnostic', step='b14-gaming-post-reboot-staging',
                        before_kib=staged_kib, after_kib=post_kib, output=post[-1200:]))
            # If the vendor's OOBE launcher cleared the staged update on boot,
            # it cannot install those bytes.  Still allow a bounded startup
            # window for an installed marker before recording strict failure.
            if post_kib < 400000:
                bootstrap_wait = min(bootstrap_wait, 300)
    bootstrap, bootstrap_ready, bootstrap_diagnosed = '', False, False
    bootstrap_deadline = time.monotonic() + bootstrap_wait
    while time.monotonic() < bootstrap_deadline:
        bootstrap = q.gssh('b14-gaming-bootstrap-status', 'log="$HOME/.local/share/Steam/logs/bootstrap_log.txt"; test -f "$log" && tail -100 "$log" || echo "Steam bootstrap log not yet available"', 60, required=False)
        completed = [m.start() for m in re.finditer(r'Installation complete|Update complete|Update finished|Update applied|No update (?:needed|required)|already up to date', bootstrap, re.I)]
        downloading = [m.start() for m in re.finditer(r'Downloading update \(', bootstrap)]
        if completed and (not downloading or completed[-1] > downloading[-1]):
            bootstrap_ready = True
            break
        if 'Download complete.' in bootstrap and not bootstrap_diagnosed:
            bootstrap_diagnosed = True
            observed = q.gssh('b14-bootstrap-process-observation',
                f'ps -u {USER} -o pid,ppid,stat,wchan:25,comm,args | grep -E "steam|pressure-vessel" | head -28 | cut -c1-210; '
                f'for p in $(ps -u {USER} -o pid=,comm= | awk \'$2=="steam" {{print $1}}\'); do '
                'echo ===PID=$p; readlink -f /proc/$p/exe; cat /proc/$p/wchan; sudo -n cat /proc/$p/stack 2>&1; '
                'for t in /proc/$p/task/*; do echo TASK=${t##*/}:$(cat $t/wchan); done | head -24; done', 90, required=False)
            fds = q.gssh('b14-bootstrap-open-fds',
                f'for p in $(ps -u {USER} -o pid=,comm= | awk \'$2=="steam" {{print $1}}\'); do '
                'echo ===PID=$p; sudo -n ls -l /proc/$p/fd 2>&1 | tail -50; done; '
                'command -v strace || true', 90, required=False)
            q.emit(dict(kind='diagnostic', step='b14-bootstrap-stalled-observation', process=observed[-6000:], fds=fds[-6000:]))
            if re.search(r'^/(?:usr|bin|sbin)/[^ \n]*/?strace$', fds, re.M):
                trace = q.gssh('b14-bootstrap-strace',
                    f'p=$(ps -u {USER} -o pid=,comm= | awk \'$2=="steam" {{print $1; exit}}\'); '
                    'test -n "$p" && sudo -n timeout 20 strace -f -tt -T -p "$p" '
                    '-e trace=file,process,signal,futex,read,write,fsync,fdatasync,mmap,mprotect,msync 2>&1 | tail -100',
                    45, required=False)
                q.emit(dict(kind='diagnostic', step='b14-bootstrap-strace', output=trace[-6000:]))
        time.sleep(30)
    verdict(q, 'b14-gaming-bootstrap', bootstrap_ready, bootstrap[-1000:])
    gpu_before_pixels = gpu_row(q.control('b14-gaming-gpu-before-pixels', 'gpu', 'stats'))
    shot, ok_pixels = None, False
    if bootstrap_ready:
        for _ in range(20):      # judge pixels only after Steam's self-update; its initial 500 MB download can leave the scanout black for tens of minutes
            shot = capture(q, 'shot-gaming', 'gaming', outside=empty_background)
            ok_pixels = bool(shot) and shot['other'] >= PIXEL_MIN_OTHER * shot['w'] * shot['h'] and shot['distinct'] >= PIXEL_MIN_DISTINCT
            if ok_pixels:
                break
            time.sleep(20)
    gpu_after_pixels = gpu_row(q.control('b14-gaming-gpu-after-pixels', 'gpu', 'stats'))
    verdict(q, 'b14-gaming-pixels', ok_pixels, dict(bootstrap_ready=bootstrap_ready, empty=empty, shot=shot, gpu_before=dict(sc_frames=gpu_before_pixels.get('sc_frames'), sc_blob_binds=gpu_before_pixels.get('sc_blob_binds')), gpu_after=dict(sc_frames=gpu_after_pixels.get('sc_frames'), sc_blob_binds=gpu_after_pixels.get('sc_blob_binds')), requirement='>=2% non-background pixels and >=8 colours; gaming mode has no desktop panel'))
    if os.environ.get('B14_HOLD_GAMING'):      # interactive debugging aid (off by default): stop here, session running, until the file appears
        q.gssh('b14-gaming-diag', f"journalctl --user -u gamescope-session --no-pager -n 40 2>&1 | cut -c1-220; ls /run/user/$(id -u {USER}); ls -l /dev/dri", 60, required=False)
        wait_end = time.monotonic() + 3600
        while time.monotonic() < wait_end and not os.path.exists(os.environ['B14_HOLD_GAMING']):
            time.sleep(5)
    # --- stability ---
    ticks, alive, hashes = 0, True, set()
    end = time.monotonic() + 60 * GAMING_MIN
    while time.monotonic() < end:
        time.sleep(30)
        ticks += 1
        out = q.gssh(f'b14-gaming-tick-{ticks}', ''.join(f"pgrep -u {USER} -f '{GAMING_PATTERN[p]}' >/dev/null || echo DEAD-{p}; " for p in GAMING_PROCS) + 'dmesg 2>/dev/null | grep -ci "out of memory\\|oom-kill" ; echo tick', 90, required=False)
        if 'tick' not in out or 'DEAD-' in out:
            alive = False
            q.emit(dict(kind='diagnostic', step='b14-gaming-dead', tick=ticks, output=out[-400:]))
            break
        s2 = capture(q, f'shot-gaming-{ticks}', f'gaming-{ticks}', outside=empty_background)
        if s2:
            hashes.add(s2['hash'])
    verdict(q, 'b14-gaming-stable', alive and ticks >= max(1, int(GAMING_MIN * 2) - 1), dict(ticks=ticks, alive=alive, distinct_frames=len(hashes), minutes=GAMING_MIN))
    # --- logout and leak ---
    q.gssh('b14-gaming-memfd-holders', "sudo -n sh -c 'for p in /proc/[0-9]*; do ls -l $p/fd 2>/dev/null | grep -i memfd | sed \"s|^|$(basename $p) $(cat $p/comm 2>/dev/null): |\"; done' | head -30", 60, required=False)
    q.as_user('b14-stop-audio', 'systemctl --user stop pipewire-pulse.socket pipewire.socket pipewire-pulse.service wireplumber.service pipewire.service', 90, required=False)
    # Tear down from the FreeBSD controller, not a fresh guest SSH login: every
    # SSH connection as deck creates another logind session and can reactivate
    # user@.service, PipeWire and dbus-broker after they have been stopped.
    uid = q.gssh('b14-gaming-user-id', f'id -u {USER}', 30).strip().splitlines()[-1]
    teardown = (f'systemctl stop sddm; loginctl terminate-user {USER}; systemctl stop user@{uid}.service; '
                f'for i in $(seq 1 23); do '
                f'if ! loginctl show-session {sid or 0} -p Id >/dev/null 2>&1 '
                f'&& ! ps -u {USER} -o comm= | grep -Eq "gamescope|steam|pipewire|wireplumber|dbus-broker|mangoapp"; '
                f'then exit 0; fi; sleep 5; done; exit 1')
    spawned = q.control('b14-gaming-logout-spawn', 'spawn', '/bin/sh', '-c', teardown, required=False)
    teardown_pid = next((row.get('pid') for row in spawned if row.get('operation') == 'spawn' and row.get('linux_errno') == 0), None)
    finished = q.control('b14-gaming-logout-wait', 'wait', str(teardown_pid), required=False) if teardown_pid else []
    stopped = any(row.get('operation') == 'wait' and row.get('linux_errno') == 0 and row.get('status') == 0 for row in finished)
    verdict(q, 'b14-gaming-logout', stopped, dict(spawn=spawned, wait=finished))
    cb.kill_sway(q, 'sway-stop', 'TERM')
    time.sleep(3.0)
    st = q.bridge('stats-end', 'stats')
    end_snd = q.snd('end-snd')
    end_gpu = gpu_row(q.control('end-gpu', 'gpu', 'stats'))
    leak = dict(bridge=dict(slots=st.get('window_slots'), objs=st.get('window_objs'), conns=st.get('conns_live')), snd=dict(streams=end_snd.get('streams_live')),
                gpu=dict(ctx=end_gpu.get('ctx_live'), blobs=end_gpu.get('blobs_live'), mapped=end_gpu.get('blobs_mapped_live'), fences=end_gpu.get('fences_pending')), logout=stopped)
    verdict(q, 'b14-gaming-no-leak', stopped and st.get('window_slots') == base_bridge.get('window_slots', 0) and st.get('window_objs') == base_bridge.get('window_objs', 0)
            and st.get('conns_live') == 0 and end_snd.get('streams_live') == 0 and end_gpu.get('ctx_live') == 0 and end_gpu.get('blobs_live') == 0 and end_gpu.get('blobs_mapped_live') == 0
            and end_gpu.get('fences_pending') == 0, leak)
    q.check('end-core-alive', q.core_alive('end-core-state'))


def desktop_gate(q):
    SESSION.clear()
    q.wait_ssh()
    if STOCK:
        stock_bootstrap(q)
    q.grow_root()
    base_bridge = q.bridge('baseline-bridge', 'stats')
    q.status('baseline')
    q.snd('baseline-snd')
    q.control('baseline-gpu', 'gpu', 'stats')
    out = q.gssh('oracle-state', 'ls /dev/dri /sys/class/drm; echo ---; cat /proc/asound/cards; echo ---; ls /sys/class/sound', 60, required=False)
    q.emit(dict(kind='diagnostic', step='b9-oracle-state', output=out[-800:]))
    q.emit(dict(kind='diagnostic', step='b9-config', ram_mib=q.args.ram_mib, root_gb=cs.ROOT_GB, kwin_compose=KWIN_COMPOSE or '(default)', session_env=SESSION_ENV, type_mode=TYPE_MODE,
                krunner_keys=KRUNNER_KEYS, kbd_keepalive=KBD_KEEPALIVE, load_min=LOAD_MIN, apt_recommends=bool(not APT_RECOMMENDS), plasma_packages=PLASMA_PACKAGES.split()))
    # --- the outer compositor, the bridge, the typing tool ---
    q.native_server_dir_setup()
    q.run('install-sway-grim-wtype', 'env ASSUME_ALWAYS_YES=yes pkg install -y sway grim wtype wl-clipboard', 900)
    q.mgmt('b9-wtype-version', f'test -x {WTYPE} && pkg info wtype | head -4')
    add = q.bridge('add-wayland', 'add', '--dir', cb.SERVER_DIR, '--name', 'wayland-0', '--guest', cs.BRIDGE_GUEST, '--mode', '0666', '--max-conn', '16')
    q.check('b9-endpoint-added', add.get('eps_live') == 1, add)
    time.sleep(2.0)
    cb.start_sway(q, 'sway-start')
    # --- the guest's packages: the session's audio/Vulkan base (as B7), then Plasma (no service may start while apt installs: policy-rc.d; the display manager is masked afterwards) ---
    q.gssh('apt-update', DISTRO['update'], 600)
    q.gssh('install-base-packages', f'{DISTRO["install"]} {BASE_PACKAGES}', 2400)
    policy = "printf '#!/bin/sh\\nexit 101\\n' | sudo -n tee /usr/sbin/policy-rc.d >/dev/null && sudo -n chmod 755 /usr/sbin/policy-rc.d; " if DEBIAN_FAMILY else ''
    packages = PLASMA_PACKAGES + (' ' + KMS_PACKAGES if ROUTE == 'kms' else '')
    q.gssh('install-plasma-packages', policy + f'{DISTRO["install"]} {APT_RECOMMENDS} {packages}; rc=$?; ' + ('sudo -n rm -f /usr/sbin/policy-rc.d; ' if DEBIAN_FAMILY else '')
           + ('' if ROUTE == 'kms' else 'sudo -n systemctl mask sddm.service >/dev/null 2>&1; ') + 'exit $rc', 3600)
    q.emit(dict(kind='diagnostic', step='b9-disk-after-install', output=q.gssh('b9-disk', 'df -h / /tmp /home /run /var/lib 2>&1; df -i / 2>&1 | tail -2; free -m | head -2', 60, required=False)[-1500:]))
    have = q.gssh('b9-binaries', f'for b in {" ".join(REQUIRED_BINARIES)}; do command -v $b >/dev/null && echo "have $b" || echo "MISSING $b"; done', 60, required=False)
    q.check('b9-packages', all(f'have {b}' in have for b in REQUIRED_BINARIES), have)
    # KWin 5.27 crashed in QV4::ExecutionEngine::ExecutionEngine (Qt5 QML's JS engine): reproduce it without Plasma and strace what the engine's startup asks the kernel for
    q.gscp_text('b9-qmlprobe-script', "#!/bin/sh\n" + (f'{DISTRO["install"]} python3-pyqt5 python3-pyqt5.qtquick strace' if DISTRO_NAME == 'ubuntu' else f'{DISTRO["install"]} strace') + " >/dev/null 2>&1\n"
                "cat > /tmp/qjs.py <<'PYEOF'\nimport sys\nfrom PyQt5.QtCore import QCoreApplication\nfrom PyQt5.QtQml import QJSEngine\napp = QCoreApplication(sys.argv)\ne = QJSEngine()\nprint('QJS-OK', e.evaluate('6*7').toInt())\nPYEOF\n"
                "strace -f -o /tmp/qml.strace python3 /tmp/qjs.py 2>&1 | tail -4; echo rc=$?\n"
                "echo --- last syscalls; tail -22 /tmp/qml.strace\necho --- failed mm calls; grep -E '(mmap|mprotect|madvise|mremap|munmap)\\(.*= -1 E' /tmp/qml.strace | tail -12\n", '/tmp/qmlprobe.sh')
    if os.environ.get('B9_HOLD_FILE'):        # interactive debugging aid, off by default: wait here (guest up, packages installed) until the file appears (or B9_HOLD_MIN minutes)
        end = time.monotonic() + 60 * int(os.environ.get('B9_HOLD_MIN', '90'))
        while time.monotonic() < end and not os.path.exists(os.environ['B9_HOLD_FILE']):
            time.sleep(5)
    qml = q.gssh('b9-qml-probe', 'sh /tmp/qmlprobe.sh 2>&1 | tail -70', 600, required=False)
    q.emit(dict(kind='diagnostic', step='b9-qml-probe', output=qml[-6000:]))
    q.gssh('session-user-groups', f'sudo -n usermod -aG audio,video,render {USER}; id {USER}; UID_=$(id -u {USER}); sudo -n systemctl restart user@$UID_.service; sleep 3; systemctl is-active user@$UID_.service', 90)
    q.gssh('b9-mkdir', f'mkdir -p {B9_DIR}', 30)
    for name in GUEST_FILES:
        q.gscp_to(f'scp-{name}', FIXTURES / name, f'{B9_DIR}/{name}')
    pcm = snd.tone_bytes()
    with tempfile.TemporaryDirectory() as tmp:
        wav = Path(tmp) / 'tone.wav'
        wav.write_bytes(snd.wav_bytes(pcm))
        q.gscp_to('scp-tone', wav, '/tmp/tone.wav')
    q.gssh('b9-chmod', f'chmod 755 {B9_SH} {B9_SESSION_SH} {VK_HOLD}; sudo -n rm -f /tmp/session.log /tmp/session.*.pid {TYPED_FILE} {LOAD_TYPED_FILE}; sudo -n rm -rf /tmp/b9-load; ls -l {B9_DIR}', 30)
    q.emit(dict(kind='diagnostic', step='b9-prep', output=b9(q, 'b9-prep', 'prep', limit=60)[-300:]))
    empty = capture(q, 'shot-empty', 'empty')
    q.check('b9-empty-screen', empty is not None and empty['other'] <= (4000 if ROUTE == 'kms' else 0), empty)      # route K: the scanout window's thin frame is not a desktop
    empty_background = empty['background']
    if ROUTE == 'kms':
        sid = kms_login(q)
        sessions = q.gssh('session-list', 'loginctl list-sessions --no-legend', 120 if STOCK else 30, required=False)
        q.check('b9-session-started', bool(sid), sessions)
    else:
        # --- the login: SPAWN of systemd-run, like the controller does, with startplasma-wayland as the session command ---
        setenv = [f'--setenv=WAYLAND_DISPLAY={cs.BRIDGE_GUEST}', '--setenv=XDG_SESSION_TYPE=wayland', '--setenv=XDG_SESSION_CLASS=user', '--setenv=XDG_SESSION_DESKTOP=KDE']
        if KWIN_COMPOSE:
            setenv.append(f'--setenv=KWIN_COMPOSE={KWIN_COMPOSE}')          # a recorded workaround (b9-config), never a default
        setenv += [f'--setenv={item}' for item in SESSION_ENV]
        pid = q.spawn('session-start', '/usr/bin/systemd-run', f'--uid={USER}', '-p', 'PAMName=login', '--collect', f'--unit={cs.SESSION_UNIT}', *setenv, '/bin/sh', B9_SESSION_SH, console=True)
        q.wait('session-start', pid, expected_status=None)
        deadline = time.monotonic() + 90
        sessions, sid = '', ''
        while time.monotonic() < deadline and not sid:
            # the login's own session id is what pam_systemd exported to the session command (an ssh login of the gate is a different, transient session)
            sessions = q.gssh('session-list', "grep -m1 '^XDG_SESSION_ID=' /tmp/session.log 2>&1; loginctl list-sessions --no-legend", 30, required=False)
            for line in sessions.splitlines():
                if line.startswith('XDG_SESSION_ID='):
                    sid = line.split('=', 1)[1].strip()
            if not sid:
                time.sleep(3)
        q.check('b9-session-started', bool(sid), sessions)
    if ROUTE == 'kms':
        env_lines = q.gssh('b9-session-env', "sudo -n cat /proc/$(pgrep -u " + USER + " -x plasmashell | head -1)/environ | tr '\\0' '\\n' | grep -E '^(DBUS_SESSION_BUS_ADDRESS|XDG_[A-Z_]+|WAYLAND_DISPLAY|DISPLAY|HOME|USER|LANG)=' | head -30", 30, required=False)
    else:
        env_lines = q.gssh('b9-session-env', "grep -E '^(DBUS_SESSION_BUS_ADDRESS|XDG_[A-Z_]+|WAYLAND_DISPLAY|DISPLAY|KWIN_[A-Z_]+|HOME|USER|LANG)=' /tmp/session.log | head -30", 30, required=False)
    q.emit(dict(kind='diagnostic', step='b9-session-env', output=env_lines))
    bus = re.search(r'^DBUS_SESSION_BUS_ADDRESS=(\S+)', env_lines, re.M)
    if bus and bus.group(1) != f'unix:path=/run/user/{q.gssh("b9-uid", f"id -u {USER}", 30, required=False).strip()}/bus':
        SESSION['dbus'] = bus.group(1)
    details = ''
    for attempt in range(4 if STOCK else 1):      # a stock desktop's first minutes starve sshd/logind on the 2 vCPUs: an empty answer is a timeout, ask again
        details = q.gssh('session-show', f'loginctl show-session {sid} -p Id -p Active -p State -p Type -p Class -p Desktop -p Seat -p User -p Name -p Leader -p Scope 2>&1; '
                         f'systemctl status {cs.SESSION_UNIT} --no-pager 2>&1 | head -20', 120 if STOCK else 60, required=False)
        if details.strip():
            break
        time.sleep(20)
    q.emit(dict(kind='diagnostic', step='b9-session-identity', output=details[-1500:]))
    if not ('Active=yes' in details or 'State=active' in details or 'State=online' in details):
        crash_diag(q, 'session-ended')
    q.check('b9-session-active', 'Active=yes' in details or 'State=active' in details or 'State=online' in details, details)
    if DISTRO_NAME == 'ubuntu' and ROUTE == 'kms':
        q.check('b9-kms-wayland-session', 'Type=wayland' in details and 'Seat=seat0' in details, details)
    # --- the nested desktop: bounded waits, journal tail on timeout ---
    base_pids, nested, idle, idle_test = wait_desktop(q, sid, empty_background)
    versions = b9(q, 'b9-versions', 'versions', limit=180)
    q.emit(dict(kind='diagnostic', step='b9-versions', output=versions[-3000:]))
    kwin = b9(q, 'b9-kwin-info', 'kwin-info', limit=120)
    q.emit(dict(kind='diagnostic', step='b9-kwin-info', output=kwin[-5000:], compositing=(re.search(r'B9_KWIN compositing=(.*)', kwin) or [None, None])[1], renderer=(re.search(r'B9_KWIN renderer=(.*)', kwin) or [None, None])[1]))
    q.emit(dict(kind='diagnostic', step='b9-session-show-short', output=q.gssh('b9-session-show-short', f'loginctl show-session {sid} -p Type -p Class -p Desktop -p Active -p Seat 2>&1', 30, required=False)))
    q.emit(dict(kind='diagnostic', step='b9-crashes-early', output=b9(q, 'b9-crashes-early', 'crashes', limit=120)[-1500:]))
    q.emit(dict(kind='diagnostic', step='b9-mem-idle', output=b9(q, 'b9-mem-idle', 'mem', limit=60)[-1500:]))
    if KBD_KEEPALIVE and ROUTE != 'kms':
        start_keyboard_keepalive(q)
    time.sleep(3.0)
    idle2 = capture(q, 'shot-desktop-idle-2', 'idle2', outside=empty_background)
    if os.environ.get('B9_HOLD2_FILE'):       # interactive debugging aid, off by default: hold with the desktop up until the file appears (or B9_HOLD_MIN minutes)
        end = time.monotonic() + 60 * int(os.environ.get('B9_HOLD_MIN', '90'))
        while time.monotonic() < end and not os.path.exists(os.environ['B9_HOLD2_FILE']):
            time.sleep(5)
    # --- Konsole by typing, the typed command, the changed capture ---
    konsole = konsole_proof(q, empty_background)
    phase_diag(q, 'after-konsole')
    # --- Dolphin: the same way; a window pixel change ---
    capture(q, 'shot-before-dolphin', 'before-dolphin', outside=empty_background)
    dolphin = launch_app(q, 'dolphin', 'dolphin')
    wait_window(q, 'dolphin', 'before-dolphin', APP_WINDOW_WAIT)
    time.sleep(3.0)
    dolphin_shot = capture(q, 'shot-after-dolphin', 'dolphin', outside=empty_background)
    dolphin_diff = diff_captures(q, 'b9-dolphin-diff', 'before-dolphin', 'dolphin')
    dolphin_pids = pids_of(q, 'b9-dolphin-pids', 'dolphin')
    phase_diag(q, 'after-dolphin')
    q.gssh('b9-dolphin-close', f'pkill -u {USER} -x dolphin; sleep 2; true', 30, required=False)
    # --- clipboard inside the nested session ---
    clip = clip_stock_proof(q) if (STOCK and 'wl-copy' not in REQUIRED_BINARIES and 'have wl-copy' not in have) else b9(q, 'b9-clip', 'clip', limit=120)
    pre_paste = q.bridge('b9-bridge-before-paste', 'stats')
    paste = paste_proof(q, pre_paste) if ROUTE != 'kms' else dict(o2g=None, g2o=None, nested=None, before=pre_paste, after=pre_paste)
    q.emit(dict(kind='diagnostic', step='b9-clip', output=clip[-1500:]))
    # --- Vulkan inside the nested desktop: the Venus adapter; GL on llvmpipe as a diagnostic ---
    gpu = b9(q, 'b9-gpu', 'gpu', limit=300)
    q.emit(dict(kind='diagnostic', step='b9-gpu', output=gpu[-2500:]))
    index = re.search(r'B9_GPU index=(-?\d+) name=(.*)', gpu)
    cube = b9(q, 'b9-vkcube', 'vkcube 600 900', limit=1000)
    q.emit(dict(kind='diagnostic', step='b9-vkcube', output=cube[-1500:]))
    gl = b9(q, 'b9-gl', 'gl', limit=120)
    q.emit(dict(kind='diagnostic', step='b9-gl-llvmpipe', output=gl[-1500:], llvmpipe='llvmpipe' in gl.lower(), frames=(re.search(r'B9_GL .*frames=(-?\d+)', gl) or [None, None])[1],
                glx_frames=(re.search(r'B9_GLX .*frames=(-?\d+)', gl) or [None, None])[1]))
    # --- audio through the distribution's default route ---
    audio = audio_route(q)
    # --- stability: load, periodic typing, then the final crash scan ---
    load = load_phase(q, base_pids, empty_background)
    q.emit(dict(kind='diagnostic', step='b9-load-summary', ticks=load['ticks'], shots=load['shots'], type_attempts=load['type_attempts'], konsole=load['konsole'], result=load['result'] and load['result'].group(1),
                final=load['final'], typed=load['typed']))
    crashes = b9(q, 'b9-crashes-final', 'crashes', limit=120)
    q.emit(dict(kind='diagnostic', step='b9-crashes-final', output=crashes[-2500:]))
    if sum(int(n) for n in re.findall(r'(?:session_log|user_journal|system_journal_uid|kernel_segfault)=(\d+)', crashes)) and STOCK:
        crash_diag(q, 'crash-lines')       # the backtrace of the crashed process, while the session still exists
    q.emit(dict(kind='diagnostic', step='b9-mem-final', output=b9(q, 'b9-mem-final', 'mem', limit=60)[-1500:]))
    final_pids = load['final_pids']
    # --- logout: terminate-session, bounded wait for the desktop to go, the outer screen, the user manager (PipeWire and the desktop daemons keep memfds), the counters ---
    q.as_user('b9-stop-audio', 'systemctl --user stop pipewire-pulse.socket pipewire.socket pipewire-pulse.service wireplumber.service pipewire.service; sleep 2; systemctl --user is-active pipewire wireplumber', 60, required=False)
    q.gssh('session-logout-cmd', f'sudo -n loginctl terminate-session {sid}; sleep 3; sudo -n systemctl stop lkl-session.service; sudo -n systemctl stop user@$(id -u ' + USER + ').service; sleep 2; sudo -n pkill -u ' + USER + ' -x "pipewire|pipewire-pulse|wireplumber|pw-play"; sleep 3; loginctl list-sessions --no-legend', 180, required=False)
    gone_deadline = time.monotonic() + 120
    left = ''
    while True:
        left = q.gssh('session-after-logout', f'loginctl show-session {sid} -p Id 2>&1; echo ---; pgrep -u {USER} -a "kwin_wayland|plasmashell|Xwayland|konsole|dolphin|vkcube|es2gears|krunner" || true', 30, required=False)
        parts = left.split('---')
        if (len(parts) > 1 and not parts[1].strip()) or time.monotonic() > gone_deadline:      # an empty answer (the ssh login after the user manager stopped is slow on stock images) is "not yet known"
            break
        time.sleep(5)
    time.sleep(2.0)
    after = capture(q, 'shot-after-logout', 'after-logout')
    q.gssh('b9-memfd-holders', "sudo -n sh -c 'for p in /proc/[0-9]*; do ls -l $p/fd 2>/dev/null | grep -i memfd | sed \"s|^|$(basename $p) $(cat $p/comm 2>/dev/null): |\"; done' | head -30", 60, required=False)
    q.gssh('b9-stop-user-manager', f'sudo -n systemctl stop user@$(id -u {USER}).service; for i in $(seq 1 15); do pgrep -u {USER} -x "pipewire|pipewire-pulse|wireplumber|kded5|kded6|plasmashell|kwin_wayland" >/dev/null || break; sleep 2; done; pgrep -u {USER} -a "kded5|kded6|plasma|kwin|pipewire|wireplumber|dbus-daemon" || true', 120, required=False)
    q.mgmt('b9-kbd-keepalive-stop', 'pkill -x wtype; true')
    cb.kill_sway(q, 'sway-stop', 'TERM')
    time.sleep(3.0)
    st = q.bridge('stats-end', 'stats')
    end_snd = q.snd('end-snd')
    end_gpu = gpu_row(q.control('end-gpu', 'gpu', 'stats'))
    leak = dict(bridge=dict(slots=st.get('window_slots'), objs=st.get('window_objs'), conns=st.get('conns_live')), snd=dict(streams=end_snd.get('streams_live')),
                gpu=dict(ctx=end_gpu.get('ctx_live'), blobs=end_gpu.get('blobs_live'), mapped=end_gpu.get('blobs_mapped_live'), fences=end_gpu.get('fences_pending')), baseline=dict(base_bridge))
    pid1 = q.gssh('b9-pid1-memfds', "sudo -n sh -c 'ls -l /proc/1/fd 2>/dev/null | grep -c memfd'", 30, required=False).strip().splitlines()
    pid1_memfds = int(pid1[-1]) if pid1 and pid1[-1].isdigit() else 0     # systemd (PID 1) keeps its own memfds (fd store): FreeBSD shared-memory objects that are not the session's
    leak['pid1_memfds'] = pid1_memfds
    # --- verdicts: logout / leak rows first, so a desktop finding never hides them ---
    head = left.split('---')[0]
    wall_ref0 = idle['wall'] if idle else None
    verdict(q, 'b9-session-logout', ('No session' in head or 'not known' in head or 'Failed to get' in head) and not left.split('---')[1].strip(), left)
    if ROUTE == 'kms':     # the scanout shows SDDM's greeter again (any capture that is not the desktop); the user's processes are gone (b9-session-logout)
        verdict(q, 'b9-window-gone', after is not None and idle is not None and after['hash'] != idle['hash'] and not pixel_test(after, empty_background, wall_ref0)[0], after)
    else:
        verdict(q, 'b9-window-gone', after is not None and after['other'] == 0, after)
    verdict(q, 'b9-no-leak', (st.get('window_slots') or 0) <= base_bridge.get('window_slots', 0) + pid1_memfds and (st.get('window_objs') or 0) <= base_bridge.get('window_objs', 0) + pid1_memfds and st.get('conns_live') == 0
            and end_snd.get('streams_live') == 0 and end_gpu.get('ctx_live') == 0 and end_gpu.get('blobs_live') == 0 and end_gpu.get('blobs_mapped_live') == 0 and end_gpu.get('fences_pending') == 0, leak)
    # 1. desktop
    verdict(q, 'b9-desktop-processes', bool(base_pids.get('kwin_wayland')) and bool(base_pids.get('plasmashell')) and bool(final_pids.get('kwin_wayland')) and bool(final_pids.get('plasmashell')),
            dict(up=base_pids, after_load=final_pids))
    wall_ref = idle['wall'] if idle else None
    konsole_test = pixel_test(konsole['stats'], empty_background, wall_ref) if konsole['stats'] else (False, {})
    verdict(q, 'b9-desktop-pixels', idle_test[0] and konsole_test[0], dict(idle=dict(ok=idle_test[0], tests=idle_test[1], stats=idle), with_konsole=dict(ok=konsole_test[0], tests=konsole_test[1], stats=konsole['stats']), empty=empty))
    konsole_diff = (konsole['diff'] or {}).get('diff_pixels', 0)
    verdict(q, 'b9-desktop-changes', bool(idle and konsole['stats'] and idle['hash'] != konsole['stats']['hash'] and konsole_diff >= PIXEL_WINDOW_DIFF),
            dict(idle_hash=idle and idle['hash'], idle2_hash=idle2 and idle2['hash'], konsole_hash=konsole['stats'] and konsole['stats']['hash'], diff=konsole['diff'], needed_pixels=PIXEL_WINDOW_DIFF))
    crash_counts = [int(n) for n in re.findall(r'(?:session_log|user_journal|system_journal_uid|kernel_segfault)=(\d+)', crashes)]
    verdict(q, 'b9-no-crash-lines', len(crash_counts) == 4 and sum(crash_counts) == 0, crashes[-1200:])
    # 2. Konsole, Dolphin, clipboard
    verdict(q, 'b9-konsole-by-keys', konsole['launch']['keys_ok'], konsole['launch'])
    verdict(q, 'b9-konsole-typed', konsole['typed'] == TYPED_EXPECT and konsole_diff >= PIXEL_WINDOW_DIFF,
            dict(typed=konsole['typed'], expected=TYPED_EXPECT, sent=konsole['type_sent'], error=konsole['type_error'], launch=konsole['launch']['method'], diff=konsole['diff']))
    dolphin_changed = (dolphin_diff or {}).get('diff_pixels', 0)
    verdict(q, 'b9-dolphin-window', bool(dolphin_pids) and dolphin_changed >= PIXEL_WINDOW_DIFF, dict(method=dolphin['method'], launch=dolphin, pids=sorted(dolphin_pids), diff=dolphin_diff, needed_pixels=PIXEL_WINDOW_DIFF))
    verdict(q, 'b9-clipboard', 'B9_CLIP ok' in clip, clip[-1200:])
    if ROUTE != 'kms':
      verdict(q, 'b9-paste-outer-to-guest', paste['o2g'], dict(bytes=PASTE_BYTES, nested_diagnostic=paste['nested']))
      verdict(q, 'b9-paste-guest-to-outer', paste['g2o'], dict(bytes=PASTE_BYTES, nested_diagnostic=paste['nested']))
    pa, pb = paste['after'], paste['before']
    if ROUTE != 'kms':
      verdict(q, 'b9-paste-relays', pa.get('relays_opened', 0) - pb.get('relays_opened', 0) >= 2 and pa.get('relays_opened', 0) == pa.get('relays_closed', -1) and pa.get('relays_rejected', 1) == 0
            and pa.get('rights_rejected', 1) == pb.get('rights_rejected', 0) == 0 and pa.get('conns_live') == 1, dict(before={k: v for k, v in pb.items() if 'relay' in k or 'rights' in k}, after={k: v for k, v in pa.items() if 'relay' in k or 'rights' in k or k == 'conns_live'}))
    # 3. Vulkan
    verdict(q, 'b9-vulkan-venus', bool(index) and int(index.group(1)) >= 0 and 'Venus' in index.group(2), gpu[-1500:])
    verdict(q, 'b9-vkcube-600', 'B9_VKCUBE rc=0' in cube, cube[-1200:])
    selected = re.findall(r'B9_VKCUBE_GPU (.*)', cube)
    selected_line = next((line for line in selected if 'elected' in line), '')
    verdict(q, 'b9-vkcube-venus-adapter', 'B9_VKCUBE rc=0' in cube and ('Venus' in selected_line if selected_line else bool(index) and 'Venus' in index.group(2)),
            dict(selected_gpu_line=selected_line or '(vkcube printed no Selected GPU line: the vulkaninfo index was used)', venus_device=index.group(0) if index else None))
    # 4. audio
    verdict(q, 'b9-wireplumber-default-sink', *audio['sink'])
    verdict(q, 'b9-default-route-played', *audio['played'])
    verdict(q, 'b9-default-route-tone', *audio['tone'])
    # 5. stability
    ticks = load['ticks']
    same = all(t['kwin'] == base_pids['kwin_wayland'] and t['plasmashell'] == base_pids['plasmashell'] for t in ticks) and final_pids.get('kwin_wayland') == base_pids['kwin_wayland'] \
        and final_pids.get('plasmashell') == base_pids['plasmashell']
    last_units = ticks[-1]['units'] if ticks else ''
    oom = any(t['oom'] not in (None, '0') for t in ticks)
    verdict(q, 'b9-load-survived', bool(ticks) and same and not oom and all(f'{u}=active' in (last_units or '') for u in ('vkcube', 'gears', 'audio')),
            dict(ticks=len(ticks), same_pids=same, oom_seen=oom, last_units=last_units, base=base_pids, final=final_pids))
    typed_lines = load['typed_count']
    verdict(q, 'b9-load-typing', load['type_attempts'] > 0 and typed_lines >= max(1, (load['type_attempts'] + 1) // 2), dict(attempts=load['type_attempts'], landed=typed_lines, konsole=load['konsole']['method']))
    result = dict(re.findall(r'(\w+)=(\d+)', load['result'].group(1))) if load['result'] else {}
    batches = int(result.get('vkcube_ok', 0))
    verdict(q, 'b9-load-vkcube', bool(result) and int(result.get('vkcube_bad', 1)) == 0 and (batches >= 1 or load['seconds'] < 300), dict(result=result, load_seconds=load['seconds']))
    verdict(q, 'b9-load-audio', bool(result) and int(result.get('audio_ok', 0)) >= 1 and int(result.get('audio_bad', 1)) == 0, dict(result=result))
    lease_diag(q, 'end', full=True)
    q.check('end-core-alive', q.core_alive('end-core-state'))


# ---------------------------------------------------------------------------------------------------------------------------------------------------------------------------------
# the capacity gate (a SECOND boot: --gpu-contexts 2)
# ---------------------------------------------------------------------------------------------------------------------------------------------------------------------------------
def hold_row(out):
    for line in out.splitlines():
        if line.startswith('{') and '"vk_hold"' in line:
            try:
                return json.loads(line)
            except ValueError:
                continue
    return None


def gpu_wait(q, step, field, value, limit=45):
    """The device's gpu stats row once FIELD equals VALUE (a closed context is released asynchronously), or the last row after LIMIT seconds."""
    deadline = time.monotonic() + limit
    while True:
        row = gpu_row(q.control(step, 'gpu', 'stats'))
        if row.get(field) == value or time.monotonic() >= deadline:
            return row
        time.sleep(3)


def capacity_gate(q):
    q.wait_ssh()
    q.grow_root()
    base = gpu_row(q.control('baseline-gpu', 'gpu', 'stats'))
    q.status('baseline')
    q.gssh('apt-update', DISTRO['update'], 600)
    q.gssh('install-vulkan', f'{DISTRO["install"]} {DISTRO["vulkan"]}', 1500)
    q.gssh('render-group', f'sudo -n usermod -aG render,video {USER}; id {USER}', 60)          # the render node is root:render 0660 (a desktop session gets it through logind ACLs)
    q.gssh('b9c-mkdir', f'mkdir -p {B9_DIR}', 30)
    q.gscp_to('scp-vk_hold.py', FIXTURES / 'vk_hold.py', VK_HOLD)
    have = q.gssh('b9c-binaries', f'command -v vulkaninfo python3; test -f {VK_HOLD} && echo have-vk_hold; ls -l /dev/dri', 60, required=False)
    q.check('b9c-packages', 'vulkaninfo' in have and 'python3' in have and 'have-vk_hold' in have and 'renderD128' in have, have)
    # one client sees the Venus device, and gives its context back when it exits
    first = hold_row(q.gssh('b9c-first-client', f'timeout 180 python3 {VK_HOLD} --hold 0; echo RC=$?', 240, required=False))
    after_first = gpu_wait(q, 'b9c-stats-after-first', 'ctx_live', 0)
    q.check('b9c-venus-visible', bool(first) and first.get('venus') is True and after_first.get('ctx_live') == 0, dict(client=first, ctx_live_after=after_first.get('ctx_live')))
    # two holders take the whole quota
    for n in (1, 2):
        q.gssh(f'b9c-hold-{n}-start', f'rm -f /tmp/b9c-hold{n}.json; nohup python3 {VK_HOLD} --hold {CAPACITY_HOLD} >/tmp/b9c-hold{n}.json 2>/tmp/b9c-hold{n}.err </dev/null & echo $!', 30)
    rows = []
    for n in (1, 2):
        row = None
        for attempt in range(40):
            row = hold_row(q.gssh(f'b9c-hold-{n}-wait', f'cat /tmp/b9c-hold{n}.json; cat /tmp/b9c-hold{n}.err | tail -3', 30, required=False))
            if row:
                break
            time.sleep(3)
        rows.append(row)
    held = gpu_row(q.control('b9c-stats-held', 'gpu', 'stats'))
    q.emit(dict(kind='diagnostic', step='b9c-held-clients', rows=rows, gpu={k: v for k, v in held.items() if k.startswith(('ctx_', 'blobs_', 'fences_'))}))
    verdict(q, 'b9c-two-held', all(r and r.get('venus') for r in rows) and held.get('ctx_live') == 2 and CONTEXTS == 2, dict(rows=rows, ctx_live=held.get('ctx_live'), contexts=CONTEXTS))
    # the third client, two ways: bounded, no signal, no Venus device
    third = q.gssh('b9c-third', f'timeout 180 python3 {VK_HOLD} --hold 0; echo RC=$?; timeout 180 vulkaninfo --summary 2>&1 | grep -i "deviceName\\|GPU[0-9]\\|ERROR\\|fail\\|no devices\\|Segm" | head -12; echo VKINFO_RC=${{PIPESTATUS[0]}}', 420, required=False)
    row = hold_row(third)
    rc = re.search(r'^RC=(\d+)', third, re.M)
    vkrc = re.search(r'VKINFO_RC=(\d+)', third)
    venus_listed = bool(row and row.get('venus')) or bool(re.search(r'deviceName.*Venus', third))
    clean = bool(rc) and int(rc.group(1)) in (0, 2) and bool(vkrc) and int(vkrc.group(1)) in (0, 1) and not venus_listed and 'Segm' not in third
    behaviour = 'fell back to llvmpipe' if row and row.get('ok') and row.get('llvmpipe') else 'no device / instance refused' if row and not row.get('ok') else 'no device listed' if row else 'no result row'
    q.emit(dict(kind='diagnostic', step='b9c-third-detail', client=row, behaviour=behaviour, output=third[-1500:]))
    stats3 = gpu_row(q.control('b9c-stats-third', 'gpu', 'stats'))
    alive = q.core_alive('b9c-core-state')
    verdict(q, 'b9c-third-clean', clean and alive, dict(rc=rc and rc.group(1), vulkaninfo_rc=vkrc and vkrc.group(1), venus_listed=venus_listed, behaviour=behaviour, core_alive=alive))
    verdict(q, 'b9c-third-counters', stats3.get('ctx_live') == 2 and stats3.get('ctx_rejected', 0) >= base.get('ctx_rejected', 0) + 1 and alive,
            dict(ctx_live=stats3.get('ctx_live'), ctx_rejected=stats3.get('ctx_rejected'), ctx_rejected_base=base.get('ctx_rejected'), ctx_lost=stats3.get('ctx_lost'), ctx_lost_live=stats3.get('ctx_lost_live'), core_alive=alive))
    # the holders end: the contexts come back and a new client gets the Venus device again
    q.gssh('b9c-holders-stop', 'pkill -TERM -f vk_hold.py; sleep 3; pkill -KILL -f vk_hold.py; true', 30, required=False)
    released = gpu_wait(q, 'b9c-stats-released', 'ctx_live', 0)
    again = hold_row(q.gssh('b9c-fourth-client', f'timeout 180 python3 {VK_HOLD} --hold 0; echo RC=$?', 240, required=False))
    verdict(q, 'b9c-recovers', released.get('ctx_live') == 0 and bool(again) and again.get('venus') is True, dict(ctx_live=released.get('ctx_live'), client=again))
    end = gpu_wait(q, 'end-gpu', 'ctx_live', 0)
    verdict(q, 'b9c-no-leak', end.get('ctx_live') == 0 and end.get('blobs_live') == 0 and end.get('blobs_mapped_live') == 0 and end.get('fences_pending') == 0,
            dict(ctx=end.get('ctx_live'), blobs=end.get('blobs_live'), mapped=end.get('blobs_mapped_live'), fences=end.get('fences_pending')))
    q.check('end-core-alive', q.core_alive('end-core-state'))


# ---------------------------------------------------------------------------------------------------------------------------------------------------------------------------------
# the degrade gate (plan 5.6 check 7): BOOT without the GPU device ("gpu=off") brings the distribution to all-software
# ---------------------------------------------------------------------------------------------------------------------------------------------------------------------------------
def degrade_gate(q):
    q.wait_ssh()
    q.grow_root()
    q.status('baseline')
    q.gssh('apt-update', DISTRO['update'], 600)
    q.gssh('install-vulkan', f'{DISTRO["install"]} {DISTRO["vulkan"]} {DISTRO["egl"]}', 1800)
    q.gssh('b9d-mkdir', f'mkdir -p {B9_DIR}', 30)
    q.gscp_to('scp-vk_hold.py', FIXTURES / 'vk_hold.py', VK_HOLD)
    have = q.gssh('b9d-binaries', f'command -v vulkaninfo python3 eglinfo; test -f {VK_HOLD} && echo have-vk_hold; echo DRI=$(ls /dev/dri 2>&1 | tr "\\n" " ")', 60, required=False)
    q.check('b9d-packages', 'vulkaninfo' in have and 'python3' in have and 'eglinfo' in have and 'have-vk_hold' in have, have)
    q.check('b9d-no-gpu-device', 'renderD128' not in have and 'card0' not in have, have)         # BOOT had no --gpu and the oracle is off: no virtio-gpu in the guest at all
    # every graphics program either runs in software or exits with an error, bounded (timeout 124 would be a hang)
    vk = q.gssh('b9d-vulkaninfo', 'timeout 120 vulkaninfo --summary 2>&1 | grep -iE "deviceName|GPU[0-9]|ERROR|fail|no devices|Segm" | head -12; echo VKINFO_RC=${PIPESTATUS[0]}', 150, required=False)
    vkrc = re.search(r'VKINFO_RC=(\d+)', vk)
    verdict(q, 'b9d-vulkan-software', bool(vkrc) and int(vkrc.group(1)) in (0, 1) and 'Venus' not in vk and 'Segm' not in vk and ('llvmpipe' in vk.lower() or re.search(r'no devices|ERROR|fail', vk, re.I) is not None), vk[-800:])
    client_out = q.gssh('b9d-client', f'timeout 120 python3 {VK_HOLD} --hold 0; echo RC=$?', 150, required=False)
    row = hold_row(client_out)
    crc = re.search(r'^RC=(\d+)', client_out, re.M)
    verdict(q, 'b9d-client-software', bool(crc) and int(crc.group(1)) in (0, 2) and not (row and row.get('venus')) and (row is None or not row.get('ok') or not row.get('devices') or bool(row.get('llvmpipe'))), client_out[-800:])      # software, or no device listed (Arch: only the Venus ICD is installed)
    egl = q.gssh('b9d-egl', 'timeout 90 eglinfo -p surfaceless -B 2>&1 | grep -iE "renderer|ERROR|fail|no " | head -6; echo EGL_RC=${PIPESTATUS[0]}', 120, required=False)
    erc = re.search(r'EGL_RC=(\d+)', egl)
    verdict(q, 'b9d-egl-software', bool(erc) and int(erc.group(1)) in (0, 1) and 'zink' not in egl.lower() and 'Venus' not in egl and ('llvmpipe' in egl.lower() or re.search(r'ERROR|fail|no ', egl, re.I) is not None), egl[-800:])
    hung = [x for x in (vkrc and vkrc.group(1), crc and crc.group(1), erc and erc.group(1)) if x == '124']
    verdict(q, 'b9d-no-hang', bool(vkrc and crc and erc) and not hung, dict(vulkaninfo_rc=vkrc and vkrc.group(1), client_rc=crc and crc.group(1), egl_rc=erc and erc.group(1)))
    q.check('end-core-alive', q.core_alive('end-core-state'))


# ---------------------------------------------------------------------------------------------------------------------------------------------------------------------------------
# selfcheck: no VM
# ---------------------------------------------------------------------------------------------------------------------------------------------------------------------------------
def asserted_steps(path, functions):
    """Literal step names of q.check('...') / verdict(q, '...') calls in the named functions of PATH."""
    tree = ast.parse(Path(path).read_text())
    funcs = {n.name: n for n in tree.body if isinstance(n, ast.FunctionDef)}
    names, missing = set(), [f for f in functions if f not in funcs]
    for fname in functions:
        for node in ast.walk(funcs.get(fname, ast.Module(body=[], type_ignores=[]))):
            if not isinstance(node, ast.Call):
                continue
            func = node.func
            if isinstance(func, ast.Attribute) and func.attr == 'check' and node.args and isinstance(node.args[0], ast.Constant) and isinstance(node.args[0].value, str):
                names.add(node.args[0].value)
            if isinstance(func, ast.Name) and func.id == 'verdict' and len(node.args) > 1 and isinstance(node.args[1], ast.Constant) and isinstance(node.args[1].value, str):
                names.add(node.args[1].value)
    return names, missing


def guest_subcommands_used():
    """The first word of every `b9(q, step, 'sub ...')` subcommand literal of this file."""
    tree = ast.parse(Path(__file__).read_text())
    used = set()
    for node in ast.walk(tree):
        if isinstance(node, ast.Call) and isinstance(node.func, ast.Name) and node.func.id == 'b9':
            for arg in node.args[2:]:
                text = arg.value if isinstance(arg, ast.Constant) else ''.join(p.value for p in arg.values if isinstance(p, ast.Constant)) if isinstance(arg, ast.JoinedStr) else None
                if text:
                    used.add(text.split()[0])
    return used


def selfcheck():
    report, ok = {}, True
    # 1. planned steps == asserted steps, per mode
    here = Path(__file__)
    grow_root_text = (HERE / 'core-session.py').read_text()
    for mode, steps in PLANNED.items():
        found, missing_funcs = asserted_steps(here, GATE_FUNCTIONS[mode])
        found |= {s for s in IMPLICIT if f"q.check('{s}'" in grow_root_text or f"self.check('{s}'" in grow_root_text}
        if mode == 'desktop' and (DISTRO_NAME != 'ubuntu' or ROUTE != 'kms'):
            # The KMS branches occur in the AST even when the nested route is used.
            found.difference_update(UBUNTU_KMS_STEPS)
        if mode == 'gaming' and DISTRO_NAME != 'steamos':
            # Both SteamOS-only branches are present in the AST, but neither
            # executes for the other stock gaming profiles.
            found.difference_update(STEAMOS_GAMING_STEPS)
        planned = set(steps)
        report[mode] = dict(planned=len(planned), asserted=len(found), planned_not_asserted=sorted(planned - found), asserted_not_planned=sorted(found - planned), duplicates=len(steps) - len(planned),
                            missing_functions=missing_funcs)
        ok = ok and planned == found and len(steps) == len(planned) and not missing_funcs
    # 2. every guest subcommand the gate calls exists in b9-guest.sh
    script = (FIXTURES / 'b9-guest.sh').read_text()
    used = guest_subcommands_used()
    cases = set(re.findall(r'^  ([a-z-]+)\)', script, re.M))
    report['guest_subcommands'] = dict(used=sorted(used), defined=sorted(cases), unknown=sorted(used - cases))
    ok = ok and not (used - cases)
    # 3. the typing model: wtype's keymap numbering gives every key its evdev code, and KWin's US layout reads the text back
    typing = {}
    for label, events, text in (('typed-command', type_events(TYPED_TEXT + '\n'), TYPED_TEXT + '\n'), ('load-line', type_events(f'echo LKLB9T7 >> {LOAD_TYPED_FILE}\n'), f'echo LKLB9T7 >> {LOAD_TYPED_FILE}\n'),
                                ('krunner-name', type_events(TERM_APP), TERM_APP), ('alt+f2', chord_events('alt+f2'), None), ('alt+space', chord_events('alt+space'), None)):
        args = wtype_args(events)
        sent = wtype_model(args)
        declared = [s for s in sent if s[0] == 'release'][:max(code for _, code in events)]
        real = sent[max(code for _, code in events):]
        declared_ok = [s[1] for s in declared] == list(range(1, len(declared) + 1)) and len({s[2] for s in sent}) == max(code for _, code in events)
        real_ok = [(a, c) for a, c, _ in real] == events and all(sym == keysym_name(c) for _, c, sym in real)
        decoded = decode_us_layout(events) if text is not None else None
        typing[label] = dict(events=len(events), args=len(args), declarations_ok=declared_ok, real_events_on_their_evdev_codes=real_ok, decoded=decoded, text_roundtrip=(decoded == text) if text is not None else None)
        ok = ok and declared_ok and real_ok and (text is None or decoded == text)
    typing['shell_arithmetic'] = subprocess.run(['sh', '-c', TYPED_TEXT.replace(TYPED_FILE, '/dev/stdout')], capture_output=True, text=True).stdout.strip() == TYPED_EXPECT
    ok = ok and typing['shell_arithmetic']
    typing['keysym_names_unique'] = len({keysym_name(c) for c in range(1, 126)}) == 125
    ok = ok and typing['keysym_names_unique']
    report['typing'] = typing
    # 4. the pixel tool and test on synthetic captures (a C compiler is needed)
    cc = subprocess.run(['sh', '-c', 'command -v cc'], capture_output=True, text=True).stdout.strip()
    if cc:
        exe = Path(tempfile.gettempdir()) / f'ppm_regions-selfcheck-{os.getpid()}'
        built = subprocess.run([cc, '-O2', '-Wall', '-Wextra', '-std=c99', '-o', str(exe), str(ROOT / HOST_SOURCES[0])], capture_output=True, text=True)
        if built.returncode == 0:
            report['pixels'] = pixel_selfcheck(exe)
            ok = ok and all(v is True for v in report['pixels'].values())
            exe.unlink(missing_ok=True)
        else:
            report['pixels'] = dict(build_error=built.stderr[-400:])
            ok = False
    else:
        report['pixels'] = 'no C compiler: not checked'
    # 5. shell syntax and Python syntax of the fixtures
    syntax = {}
    for name, shell in (('b9-guest.sh', 'bash'), ('b9-session.sh', 'sh')):
        syntax[name] = subprocess.run([shell, '-n', str(FIXTURES / name)], capture_output=True, text=True).returncode == 0
    syntax['vk_hold.py'] = subprocess.run([sys.executable, '-m', 'py_compile', str(FIXTURES / 'vk_hold.py')], capture_output=True, text=True).returncode == 0
    syntax['core-b9.py'] = True
    report['syntax'] = syntax
    ok = ok and all(syntax.values())
    # 6. the package lists
    packages = (BASE_PACKAGES + ' ' + PLASMA_PACKAGES).split()
    report['packages'] = dict(count=len(packages), duplicates=sorted({p for p in packages if packages.count(p) > 1}), startplasma_package='plasma-workspace-wayland' in packages)
    ok = ok and not report['packages']['duplicates']
    print(json.dumps(dict(kind='selfcheck', ok=ok, report=report), indent=1, sort_keys=True))
    return 0 if ok else 1


def write_ppm(path, w, h, pixel):
    rows = bytearray()
    for y in range(h):
        for x in range(w):
            rows += bytes(pixel(x, y))
    Path(path).write_bytes(b'P6\n%d %d\n255\n' % (w, h) + bytes(rows))


def pixel_selfcheck(exe):
    """ppm_regions + pixel_test on synthetic captures: an empty screen, a desktop (gradient wallpaper, light panel) inside a black screen, the same with a window in the middle, a uniform 'desktop'."""
    w, h = 400, 300
    tmp = Path(tempfile.mkdtemp(prefix='b9-pixels-'))
    black = (0, 0, 0)
    panel_colour = (239, 240, 241)

    def desktop(x, y, window=False):
        if x < 10 or x >= w - 10 or y < 10 or y >= h - 10:
            return black                                         # the outer screen around the window
        if y >= h - 10 - 44:
            return panel_colour                                  # a 44-row panel at the bottom of the window
        if window and 100 <= x < 220 and 60 <= y < 160:
            return (35, 38, 39)
        return (20 + (x // 3) % 90, 60 + (y // 2) % 100, 160 + (x + y) % 60)      # a gradient wallpaper

    def translucent(x, y):
        r = desktop(x, y)
        if r == black or y < h - 10 - 44:
            return r
        base = (20 + (x // 3) % 90, 60 + (y // 2) % 100, 160 + (x + y) % 60)        # a dark panel at 85 % over the wallpaper's gradient
        return tuple(int(0.85 * d + 0.15 * c) for d, c in zip((28, 30, 36), base))

    def flat(x, y):
        r = desktop(x, y)
        if r == panel_colour and 300 <= x < 340:
            return (40 + (x % 12) * 15,) * 3                                     # the clock's antialiased text
        return r if r in (black, panel_colour) else (61, 174, 233)               # a flat wallpaper

    cases = dict(empty=lambda x, y: black, desktop=desktop, window=lambda x, y: desktop(x, y, True), uniform=lambda x, y: (30, 60, 90), translucent=translucent, flat=flat)
    stats = {}
    for name, pixel in cases.items():
        path = tmp / f'{name}.ppm'
        write_ppm(path, w, h, pixel)
        outside = ['--outside', '0'] if name != 'uniform' else []
        out = subprocess.run([str(exe), str(path), *outside], capture_output=True, text=True)
        stats[name] = json.loads(out.stdout) if out.returncode == 0 and out.stdout.startswith('{') else None
    diff = subprocess.run([str(exe), '--diff', str(tmp / 'desktop.ppm'), str(tmp / 'window.ppm')], capture_output=True, text=True)
    diff_row = json.loads(diff.stdout) if diff.returncode == 0 else {}
    result = dict(
        tool_ran=all(v is not None for v in stats.values()),
        empty_is_uniform=bool(stats['empty']) and stats['empty']['other'] == 0 and stats['empty']['bbox'] == [0, 0, 0, 0],
        bbox_is_the_window=bool(stats['desktop']) and stats['desktop']['bbox'] == [10, 10, w - 10, h - 10],
        desktop_passes=bool(stats['desktop']) and pixel_test(stats['desktop'], 0)[0],
        desktop_with_window_panel_passes=bool(stats['window']) and pixel_test(stats['window'], 0, stats['desktop']['wall'])[0],
        empty_fails=not pixel_test(stats['empty'], 0)[0],
        uniform_fails=bool(stats['uniform']) and not pixel_test(stats['uniform'], 0)[0],
        diff_counts_the_window=diff_row.get('diff_pixels') == 120 * 100 and diff_row.get('diff_big', 0) > 0,
        translucent_panel_passes=bool(stats['translucent']) and pixel_test(stats['translucent'], 0)[0] and stats['translucent']['panel']['dom_pm'] < 300,
        flat_wallpaper_passes=bool(stats['flat']) and pixel_test(stats['flat'], 0)[0],
        panel_edge_found=bool(stats['desktop']) and stats['desktop']['panel']['edge_row'] == h - 10 - 44,
    )
    for path in tmp.glob('*'):
        path.unlink()
    tmp.rmdir()
    return result


def main():
    gate_args = sys.argv[1:]
    if MODE == 'selfcheck':
        return selfcheck()
    slot = k5.slot_of(gate_args)

    def default(flag, value):
        if flag not in gate_args and not any(item.startswith(flag + '=') for item in gate_args):
            sys.argv.extend([flag, str(value)])
    default('--output', cb.ROOT / f'artifacts/core-b9-{MODE}.jsonl')
    default('--ram-mib', 2048 if MODE in ('capacity', 'degrade') else RAM_MIB)
    default('--cmdline', k5.KERNEL_CMDLINE)
    q = B9Gate('bridge')
    q.contexts = CONTEXTS if MODE == 'capacity' else 0
    q.planned = [name for name in PLANNED[MODE] if not (ROUTE == 'kms' and name in KMS_NOT_APPLICABLE)]
    q.up_args = k5.up_args_for(slot)
    q.extra = dict(ssh_port=k5.ssh_port_for(slot), ready_timeout=int(os.environ.get('K5_READY_TIMEOUT', 600)))
    gate = dict(desktop=desktop_gate, capacity=capacity_gate, degrade=degrade_gate, gaming=gaming_gate)[MODE]
    return q.execute(snd.guarded(gate, common.Failure) if hasattr(snd, 'guarded') else gate)


if __name__ == '__main__':
    sys.exit(main())
