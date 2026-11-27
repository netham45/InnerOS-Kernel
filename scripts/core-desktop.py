#!/usr/bin/env python3
"""G-H1 hot connect/disconnect gate (docs/PS5_WAYLAND_VENUS_PULSE_PLAN.md 3.14, 5.5): the FreeBSD servers behind the bridge, the Venus device and the audio device die and come back while a nested
desktop session and its load run in the stock Ubuntu guest under the core.  Runs inside the machinery of the B7/B9 gates (scripts/core-session.py: login session by SPAWN of `systemd-run -p
PAMName=login`, `lklctl boot --no-oracle`, sway headless = the OUTER compositor behind the Wayland bridge, the Venus stand-in server (lavapipe virglrenderer, vtest) behind virtio-gpu, a real
PulseAudio behind virtio-snd; scripts/core-b9.py: the Plasma session, the b9-guest.sh helpers, wtype's keyboard keepalive).  14.4 / 14d only (it needs the FreeBSD packages).

    core-desktop.py hotplug --server {wayland,gpu,audio,all} [--cycles N] [--session {weston,plasma}] [--slot N] [--tier 14] --blob BLOB [--output FILE]
    core-desktop.py selfcheck                                     no VM: planned rows vs asserted rows, the guest subcommands, shell / C / Python syntax, the pure helpers

--cycles defaults to 50 (20 for --server all).  --session weston (default; B7's nested weston, a cycle takes minutes) or plasma (B9's nested Plasma, ~5 min to start with software rendering).

One cycle (server S = wayland, gpu or audio; `all` kills the three together):
 1. A new login session (nested weston | Plasma on the outer sway) and the LOAD: vkcube on the Venus adapter and es2gears_wayland (software) inside the desktop (plus the DXVK triangle of
    HOT_DXVK_CMD when set), fixtures/desktop/wl_keymap_shm.c (an SHM toucher: it maps the keymap the outer compositor sends, which the bridge IMPORTS as a window slot, and keeps touching it),
    fixtures/vk_compute.c (a blob toucher: mapped Venus blobs, fenced dispatches) and fixtures/snd_probe.c `hot streaming reopen` (a playback stream that outlives its server).
 2. KILL the server's process group on the FreeBSD side (SIGKILL in cycles 1 and 2 of 3, SIGTERM in the third: HOT_SIGNALS).
 3. WINDOW (5 s, 8 s for the GPU; HOT_SLACK_S of ssh jitter on top): wayland -> the nested desktop and its clients exit, the SHM toucher takes SIGBUS after its socket reported ECONNRESET;
    gpu -> the Venus clients abort; audio -> the stream errors, its Linux process survives; in every case no task stays in state D and the clients of the other servers are undisturbed.
 4. DOWN: a new session fails within 2 s (the bridge connection is reset); a new Vulkan instance fails cleanly or falls back to lavapipe (L1), never hangs or crashes; a new audio stream
    reports an error in bounded time (snd_probe's down phase).
 5. RESTART each server (it must be listening within 5 s of the start command), then: a NEW session, vkcube --c 60, a bit-exact audio run (aplay -> PulseAudio null sink -> parec -> pa_peer
    --check-tone, as core-snd.py real), vulkaninfo lists Venus, the stream of snd_probe recovers on the old and on a new descriptor, a new SHM toucher connects.
 6. LEAKS after logout (settled, HOT_SETTLE_S): bridge window slots/objs/conns/upcalls/relays, gpu ctx/blobs/mapped/fences, snd streams, vmproj_live (snapshot core), FreeBSD v_wire_count
    (+-64 pages), M_LKL (vmstat -m), the kproc's descriptor count, nkthread / nupcall; PID 1 and a control process unchanged; the core alive (no DEAD).
Whole run: no DEAD, no panic, no WITNESS / INVARIANTS report (`witness_detected` / `assertion_detected` of every harness record: real only on --tier 14d), PID 1 and the control process survive;
HALT, RESET and unload are the harness's cleanup (its summary is `qualified` only when they succeed).  The ledger gets one `hotplug-cycle` row per cycle and one `hotplug-summary` at the end;
each row below is an independent verdict (q.gate): one finding never hides the rest and the run still ends failed.

Structure: cycle 0 is an unjudged WARM-UP (full load, kill, restart, new session); then the guest touches (almost) all of its RAM once (row hot-pretouch), the page cache is dropped and the BASELINE is taken; cycles
1..N are judged against it with the same drop-caches + settle before every measurement.  The ledger carries the raw per-cycle counter series (`hotplug-cycle` counters, `hotplug-summary` counter_series), per-phase
FreeBSD memory samples (`wire_phases`), a guest task census and a FreeBSD memory dump per cycle.  The OUTER compositor is ps5wl (HOT_OUTER=ps5wl, default; built natively on the VM as scripts/core-kwin6.py does) and the vkcube load / rows present to it DIRECTLY with the default Venus WSI (dma-buf); HOT_OUTER=sway runs the old sway outer with the nested vkcube on Mesa's wl_shm WSI (row hot-wsi-sw-workaround, see WSI_ENV).
Bisection modes (no rows, recorded series only): HOT_BARE=session (only nested-session login/logout), HOT_BARE=server (only server kill/restart, idle guest), HOT_BARE=memfd (HOT_ROUNDS rounds per cycle of fixtures/memfd_rounds.c:
memfd_create + ftruncate + mmap + touch + munmap + close, no desktop) or HOT_BARE=import (rounds of fixtures/desktop/wl_keymap_shm.c importing the outer compositor's keymap shm); HOT_DTRACE=1 with HOT_BARE adds a DTrace of every
FreeBSD page wire/unwire around the first judged cycle (attributes of the page and the thread: ledger steps hot-dtrace-attr / -callers / -net).

Knobs (environment): HOT_SESSION (weston), HOT_SIGNALS (KILL,KILL,TERM), HOT_WINDOW_S (5), HOT_GPU_WINDOW_S (8), HOT_SLACK_S (1.5), HOT_OBSERVE_S (3: survivors are watched at least this long),
HOT_NEW_SESSION_S (2), HOT_RESTART_S (5), HOT_RESTART_SLACK_S (1: the ssh round trip of the restart command), HOT_DESKTOP_WAIT (120 weston / 900 plasma), HOT_LOAD_WARM_S (15), HOT_FRAMES (60),
HOT_SETTLE_S (90), HOT_WIRED_PAGES (64), HOT_NKTHREAD_TOL (4), HOT_VMPROJ_TOL (0), HOT_MLKL_TOL_ENTRIES (24) / HOT_MLKL_TOL_KB (128; and no strictly increasing series over >= 3 cycles), HOT_FD_SLACK (0), HOT_D_SAMPLES (5 consecutive polls of the same task and wchan), HOT_SND_DOWN_S (120),
HOT_BLOB_MIB (16), HOT_DXVK_CMD (a guest shell command, run as the session user with WAYLAND_DISPLAY = the nested socket: the DXVK triangle of core-b8.py's prefix; empty = not run),
HOT_RAM_MIB (2048 weston / 3072 plasma), HOT_PRETOUCH (1) / HOT_PRETOUCH_RESERVE_MB (150), HOT_D_SPAN_S (5) / HOT_D_WATCH_S (6), HOT_WESTON_SETTLE_S (8), HOT_WSI_DEFAULT (1: no wl_shm WSI), HOT_LOADS (a diagnostic
subset of vkcube,gears,shm,blob,snd), HOT_BARE, HOT_DTRACE, plus SESSION_ROOT_GB / SESSION_VK_INTERIM / B9_* of core-session.py and core-b9.py (plasma).  The tree this runs from is synced to the VM: run it from a frozen copy.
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

MODES = ('hotplug', 'selfcheck')
MODE = sys.argv.pop(1) if len(sys.argv) > 1 and sys.argv[1] in MODES else 'hotplug'
SERVERS = ('wayland', 'gpu', 'audio')


def take_option(flag, default=None):
    """Remove `--flag V` / `--flag=V` from sys.argv (the harness's own parser must not see it) and return V."""
    value = default
    for index, item in enumerate(list(sys.argv)):
        if item == flag and index + 1 < len(sys.argv):
            value = sys.argv[index + 1]
            del sys.argv[index:index + 2]
            break
        if item.startswith(flag + '='):
            value = item.split('=', 1)[1]
            del sys.argv[index]
            break
    return value


SERVER = take_option('--server', 'all')
SESSION_TYPE = take_option('--session', os.environ.get('HOT_SESSION', 'weston'))
_cycles = take_option('--cycles', None)
if SERVER not in SERVERS + ('all',):
    sys.exit(f'--server must be one of {", ".join(SERVERS)}, all (got {SERVER!r})')
if SESSION_TYPE not in ('weston', 'plasma'):
    sys.exit(f'--session must be weston or plasma (got {SESSION_TYPE!r})')
CYCLES = int(_cycles) if _cycles is not None else (20 if SERVER == 'all' else 50)
if CYCLES < 1:
    sys.exit('--cycles must be at least 1')
KILLED = SERVERS if SERVER == 'all' else (SERVER,)
# the guest's root image: core-session.py reads SESSION_ROOT_GB when it is imported
os.environ.setdefault('SESSION_ROOT_GB', '14' if SESSION_TYPE == 'plasma' else '10')


def load(name, filename):
    spec = importlib.util.spec_from_file_location(name, HERE / filename)
    module = importlib.util.module_from_spec(spec)
    sys.modules[name] = module
    spec.loader.exec_module(module)
    return module


b9m = load('core_b9_for_desktop', 'core-b9.py')
cs = b9m.cs
snd, cb, k5, common, wu = cs.snd, cs.cb, cs.k5, cs.common, cs.wu
ven = cs.ven

USER = cs.SESSION_USER
GUEST_DIR = f'/home/{USER}/hot'
HOT_SH = f'{GUEST_DIR}/hot-guest.sh'
WLK = f'{GUEST_DIR}/wl_keymap_shm'
SND_PROBE = f'{GUEST_DIR}/snd_probe'
VK_COMPUTE = f'{GUEST_DIR}/vk_compute'
SPV = f'{GUEST_DIR}/comp.spv'
HOT_DIR = '/tmp/hot'
BRIDGE_SOCKET = cs.BRIDGE_GUEST
WESTON_SOCKET = 'wayland-1'
WESTON_SESSION_SH = f'/home/{USER}/lkl-hot-session.sh'
WESTON_SESSION_SCRIPT = cs.SESSION_SCRIPT.replace(cs.NESTED, WESTON_SOCKET)
MEMFD_ROUNDS = f'{GUEST_DIR}/memfd_rounds'
HOST_FIXTURES = (('fixtures/desktop/wl_keymap_shm.c', WLK), ('fixtures/snd_probe.c', SND_PROBE), ('fixtures/memfd_rounds.c', MEMFD_ROUNDS))
VENUS_ENV = 'VK_DRIVER_FILES=/usr/share/vulkan/icd.d/virtio_icd.json VK_ICD_FILENAMES=/usr/share/vulkan/icd.d/virtio_icd.json'


def knob(name, default, cast=float):
    return cast(os.environ.get(name, default))


WINDOW_S = knob('HOT_WINDOW_S', '5')
GPU_WINDOW_S = knob('HOT_GPU_WINDOW_S', '8')
SLACK_S = knob('HOT_SLACK_S', '1.5')
OBSERVE_S = knob('HOT_OBSERVE_S', '3')
NEW_SESSION_S = knob('HOT_NEW_SESSION_S', '2')
RESTART_S = knob('HOT_RESTART_S', '5')
RESTART_SLACK_S = knob('HOT_RESTART_SLACK_S', '1')
DESKTOP_WAIT = knob('HOT_DESKTOP_WAIT', '900' if SESSION_TYPE == 'plasma' else '120')
LOAD_WARM_S = knob('HOT_LOAD_WARM_S', '15')
FRAMES = knob('HOT_FRAMES', '60', int)          # 0: do not run vkcube after the restart (diagnostic; the row then fails)
SETTLE_S = knob('HOT_SETTLE_S', '90')
WIRED_PAGES = knob('HOT_WIRED_PAGES', '64', int)
NKTHREAD_TOL = knob('HOT_NKTHREAD_TOL', '4', int)
VMPROJ_TOL = knob('HOT_VMPROJ_TOL', '0', int)
MLKL_TOL_ENTRIES = knob('HOT_MLKL_TOL_ENTRIES', '24', int)          # M_LKL: entries (InUse) within +-N of the baseline (the count moves by a few between two measurements) ...
MLKL_TOL_KB = knob('HOT_MLKL_TOL_KB', '128', int)          # ... and MemUse (bytes) within +-N KiB, and neither series may grow strictly monotonically over >= 3 judged cycles
FD_SLACK = knob('HOT_FD_SLACK', '0', int)
D_SAMPLES = knob('HOT_D_SAMPLES', '5', int)
D_SPAN_S = knob('HOT_D_SPAN_S', '5')
D_WATCH_S = knob('HOT_D_WATCH_S', '6')
# the nested desktop must be gone this long after its outer compositor died.  Plasma's session restarts KWin a few times (each new KWin fails at once: its pid changes every second) before it gives up (~10 s measured):
# the window of the clients (5 s) is not the desktop's
DESKTOP_EXIT_S = knob('HOT_DESKTOP_EXIT_S', '25' if SESSION_TYPE == 'plasma' else '0')
WESTON_SETTLE_S = knob('HOT_WESTON_SETTLE_S', '8')
PRETOUCH = knob('HOT_PRETOUCH', '1', int)
PRETOUCH_RESERVE_MB = knob('HOT_PRETOUCH_RESERVE_MB', '150', int)          # MiB of guest RAM the pre-touch leaves untouched
SND_DOWN_S = knob('HOT_SND_DOWN_S', '120')
BLOB_MIB = knob('HOT_BLOB_MIB', '16', int)
DXVK_CMD = os.environ.get('HOT_DXVK_CMD', '')
BARE = os.environ.get('HOT_BARE', '')          # a bisection mode, no verdict rows: `session` = only nested-session login/logout cycles (no server killed), `server` = only kill/restart of the servers with an idle guest (no session)
if BARE not in ('', 'session', 'server', 'memfd', 'import'):
    sys.exit('HOT_BARE must be session, server, memfd or import')
ROUNDS = knob('HOT_ROUNDS', '10', int)          # memfd / import: rounds per cycle (v_wire_count is sampled after every round)
MEMFD_MIB = knob('HOT_MEMFD_MIB', '16', int)
MEMFD_CHUNKS = knob('HOT_MEMFD_CHUNKS', '1', int)
DTRACE = os.environ.get('HOT_DTRACE', '') == '1'          # with HOT_BARE: a DTrace of every wire/unwire on the FreeBSD side around the first judged cycle; the net (add - sub) per kernel stack goes to the ledger
LOADS = [n for n in os.environ.get('HOT_LOADS', '').split(',') if n]          # a diagnostic subset of the load (bisecting a counter's growth); rows of the dropped programs then fail
RAM_MIB = knob('HOT_RAM_MIB', '3072' if SESSION_TYPE == 'plasma' else '2048', int)
# The OUTER compositor.  ps5wl (the console's own compositor, built natively on the VM like scripts/core-kwin6.py: zwp_linux_dmabuf_v1 over host memory) is the default: the vkcube load and
# the vkcube rows present to it DIRECTLY (default Venus WSI, dma-buf path).  Why: fixtures/venus_standin/0009-standin-gpu-device-type.patch makes the lavapipe stand-in report
# VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU (CPU through p10), so Mesa's Venus takes the GPU WSI path, which a nested weston (pixman) or KWin 5 (no linux-dmabuf) cannot serve: vkcube's swapchain
# fails (demo_init_vk_swapchain) after a 10-15 s stall.  Not a core regression.  The nested desktop (gears, shm, session) still runs on ps5wl.  HOT_OUTER=sway selects the old
# sway outer, whose nested vkcube then runs Mesa's software (wl_shm) WSI (MESA_VK_WSI_DEBUG=sw), a labelled diagnostic (HOT_WSI_DEFAULT=1: the default path there).
OUTER = os.environ.get('HOT_OUTER', 'sway' if SESSION_TYPE == 'plasma' else 'ps5wl')          # KWin 5.27 (Ubuntu's Plasma) does not start on ps5wl: startplasma-wayland "could not determine $DISPLAY"
if OUTER not in ('ps5wl', 'sway'):
    raise SystemExit('HOT_OUTER must be ps5wl or sway')
WSI_ENV = {'MESA_VK_WSI_DEBUG': 'sw'} if OUTER == 'sway' and os.environ.get('HOT_WSI_DEFAULT') != '1' else {}
SIGNALS = [s for s in os.environ.get('HOT_SIGNALS', 'KILL,KILL,TERM').split(',') if s]

# ---------------------------------------------------------------------------------------------------------------------------------------------------------------------------------
# the plan
# ---------------------------------------------------------------------------------------------------------------------------------------------------------------------------------
FIXED = ['session-root-grown', 'hot-endpoint-added', 'hot-empty-screen' if OUTER == 'sway' else 'hot-outer-dmabuf', 'hot-packages', 'hot-fixtures-built', 'hot-venus-present', 'hot-wsi-sw-workaround',
         'hot-pretouch', 'hot-baseline', 'hot-no-dead-no-panic', 'hot-witness-clean', 'hot-pid1-survives', 'end-core-alive'] + (['hot-ps5wl-built'] if OUTER == 'ps5wl' else [])
CYCLE_ROWS = ['hot-session-up', 'hot-load-up', 'hot-kill-effective', 'hot-no-d-state', 'hot-restart-5s', 'hot-new-session', 'hot-frames-60', 'hot-audio-bit-exact', 'hot-vulkaninfo-venus',
              'hot-pid1-control-alive', 'hot-core-alive']
LEAK_ROWS = ['hot-leak-bridge', 'hot-leak-gpu', 'hot-leak-snd', 'hot-leak-vmproj', 'hot-leak-wired', 'hot-leak-mlkl', 'hot-leak-kproc-fds', 'hot-leak-nkthread']
SERVER_ROWS = {
    'wayland': ['hot-wl-desktop-exits', 'hot-wl-shm-sigbus', 'hot-wl-new-session-fails'],
    'gpu': ['hot-gpu-clients-abort', 'hot-gpu-new-vulkan-clean'],
    'audio': ['hot-snd-process-survives', 'hot-snd-stream-errors', 'hot-snd-start-error', 'hot-snd-recovers'],
}
ISOLATION_ROW = 'hot-isolation'          # a single-server run: the other servers' clients are undisturbed
GATE_FUNCTIONS = ('hotplug_gate', 'run_cycle', 'setup', 'build_ps5wl', 'leak_rows', 'end_rows', 'pretouch')
# steps asserted by cs.SessionGate itself (found by the selfcheck in core-session.py's grow_root)
IMPLICIT = {'session-root-grown'}


def planned_rows(server=None):
    server = server or SERVER
    killed = SERVERS if server == 'all' else (server,)
    rows = list(FIXED) + CYCLE_ROWS + LEAK_ROWS
    for name in killed:
        rows += SERVER_ROWS[name]
    if server != 'all':
        rows.append(ISOLATION_ROW)
    return rows


# ---------------------------------------------------------------------------------------------------------------------------------------------------------------------------------
# state shared by the helpers (one gate per process)
# ---------------------------------------------------------------------------------------------------------------------------------------------------------------------------------
CTX = {}              # cycle / server / sig of the row being judged (merged into every verdict's details)
ROWS = []             # (cycle, row, ok) of every verdict
CYCLE_LOG = []        # one dict per cycle: timings and the verdicts
STATE = {}            # gpu_index, control (pid, start), pid1 start, baseline


def verdict(q, name, condition, details=None):
    """An independent row: a failing verdict is recorded (assertion + gate rows) and the gate goes on, so one finding never hides the rest; the run still ends failed."""
    ROWS.append((CTX.get('cycle'), name, bool(condition)))
    if CTX.get('warmup'):          # cycle 0 is not judged: the row is recorded for the log only
        q.emit(dict(kind='diagnostic', step='warmup-' + name, ok=bool(condition), details=dict(CTX, details=details)))
        return bool(condition)
    return q.gate(name, lambda: q.check(name, condition, dict(CTX, details=details)))


def gpu_row(rows):
    return next((r for r in rows if r.get('operation') == 'gpu'), {})


class DesktopGate(cs.SessionGate):
    """cs.SessionGate plus: every harness record is scanned for panic / WITNESS / INVARIANTS flags (the harness only raises on a panic)."""

    def __init__(self, *args, **kwargs):
        super().__init__(*args, **kwargs)
        self.findings = []

    def note_row(self, row):
        guest = row.get('guest') if isinstance(row.get('guest'), dict) else row
        flags = [key for key in ('panic_detected', 'witness_detected', 'assertion_detected') if guest.get(key)]
        if flags:
            self.findings.append(dict(step=row.get('step'), flags=flags, cycle=CTX.get('cycle')))

    def emit(self, row):
        self.note_row(row)
        super().emit(row)

    def execute(self, callback):
        status = super().execute(callback)
        if status == 0 and self.findings:           # a report during the harness's own cleanup (HALT / RESET / unload) comes after the last row
            print(json.dumps(dict(kind='hotplug-findings-after-gate', findings=self.findings)), flush=True)
            return 1
        return status


# ---------------------------------------------------------------------------------------------------------------------------------------------------------------------------------
# guest helpers
# ---------------------------------------------------------------------------------------------------------------------------------------------------------------------------------
def hot(q, step, *subcommands, limit=90):
    """fixtures/desktop/hot-guest.sh SUBCOMMAND as the session user, in the session's runtime environment."""
    return q.as_user(step, f'export HOT_DIR={HOT_DIR}; ' + '; '.join(f'{HOT_SH} {sub}' for sub in subcommands), limit, required=False)


def last_row(text, fixture, **match):
    rows = [r for r in snd.parse_rows(text, fixture) if all(r.get(k) == v for k, v in match.items())]
    return rows[-1] if rows else None


def parse_status(text):
    """The `status` answer of hot-guest.sh: {procs: {name: {pid, alive, rc, age}}, d: {pid: (comm, wchan)} (USER tasks in state D), desktop: {weston, kwin, plasmashell: [pids]}, guest_now}."""
    procs = {}
    for m in re.finditer(r'^HOT_PROC name=(\S+) pid=(\d*) alive=([01]) rc=(\S*) age=(\S*)', text, re.M):
        procs[m.group(1)] = dict(pid=int(m.group(2) or 0), alive=m.group(3) == '1', rc=m.group(4) or None, age=float(m.group(5)) if m.group(5) else None)
    d = {}
    found = re.search(r'^HOT_DSTATE (.*)$', text, re.M)
    for item in (found.group(1).split() if found else []):
        pid, _, rest = item.partition(':')
        comm, _, wchan = rest.partition(':')
        if pid.isdigit():
            d[int(pid)] = (comm, wchan)
    desktop = {}
    found = re.search(r'^HOT_DESKTOP (.*)$', text, re.M)
    for item in (found.group(1).split() if found else []):
        key, _, value = item.partition('=')
        desktop[key] = [int(x) for x in value.split(',') if x.isdigit()]
    now = re.search(r'^HOT_NOW t=([0-9.]+)', text, re.M)
    return dict(procs=procs, d=d, desktop=desktop, guest_now=float(now.group(1)) if now else None, ok=bool(now))


def desktop_up(status):
    names = ('weston',) if SESSION_TYPE == 'weston' else ('kwin', 'plasmashell')
    return any(status['desktop'].get(n) for n in names)


# the comm prefixes of the guest programs that are clients of each server (a task in D that is not one of the killed group's clients is not judged: an LKL fence wait of a client of a LIVE server is D too)
CLIENT_COMMS = {
    'wayland': ('wl_keymap_shm', 'vkcube', 'es2gears', 'weston', 'kwin', 'plasmashell', 'Xwayland', 'konsole', 'dolphin'),
    'gpu': ('vk_compute', 'vkcube', 'vulkaninfo', 'python3', 'wine', 'es2gears'),
    'audio': ('snd_probe', 'sudo', 'aplay', 'pipewire', 'wireplumber', 'pw-play'),
}


def client_comms(servers):
    return tuple(c for s in servers for c in CLIENT_COMMS[s])


def sample_of(status, arrived):
    return dict(t=status['guest_now'] if status['guest_now'] is not None else arrived, arrived=arrived, d=status['d'])


def stuck_in_d(samples, comms, run=None, span=None):
    """User tasks of the killed servers' clients that stayed in state D with the SAME wchan for `run` consecutive samples covering at least `span` seconds (a short wait is not stuck).
    SAMPLES: [{t, d: {pid: (comm, wchan)}}] in time order.  Returns {pid: (comm, wchan)}."""
    run = run or D_SAMPLES
    span = D_SPAN_S if span is None else span
    stuck, streak = {}, {}
    for sample in samples:
        seen = {pid: cw for pid, cw in sample['d'].items() if cw[0].startswith(comms)}
        for pid, cw in seen.items():
            if pid in streak and streak[pid]['cw'] == cw:
                streak[pid]['n'] += 1
            else:
                streak[pid] = dict(cw=cw, n=1, t0=sample['t'])
            if streak[pid]['n'] >= run and sample['t'] - streak[pid]['t0'] >= span:
                stuck[pid] = cw
        for pid in list(streak):
            if pid not in seen:
                del streak[pid]
    return stuck


SERVER_PROCS = {
    'wayland': ('/tmp/ps5wl.pid', ('ps5wl',)) if OUTER == 'ps5wl' else ('/tmp/sway.pid', ('sway',)),
    'gpu': ('/tmp/virgl_test_server.pid', ('virgl_test_server', 'virgl_render_server')),
    'audio': ('/tmp/lkl-pa.pid', ('pulseaudio',)),
}


# ---------------------------------------------------------------------------------------------------------------------------------------------------------------------------------
# the outer compositor: ps5wl (default) or sway
# ---------------------------------------------------------------------------------------------------------------------------------------------------------------------------------
PS5WL_FREEBSD = '/opt/ps5wl/bin/ps5wl'


def build_ps5wl(q):
    """ps5wl = the console's compositor (wlroots 0.20.2 + the ps5 patch set, headless/pixman) built natively on the VM exactly like scripts/core-kwin6.py does (the sources are ps5-wayland's, unmodified)."""
    kw6 = load('core_kwin6_for_desktop', 'core-kwin6.py')
    have = q.mgmt('hot-ps5wl-have', f'test -x {PS5WL_FREEBSD} && echo yes || echo no').strip()
    if have != 'yes':
        kw6.mgmt_put(q, 'hot-ps5wl-stage', kw6.ps5wl_source_tar(), 'rm -rf /tmp/ps5wl-src && mkdir -p /tmp/ps5wl-src && tar -x -C /tmp/ps5wl-src')
        out = q.mgmt('hot-ps5wl-build', 'cd /tmp/ps5wl-src && sh build.sh /tmp/ps5wl-src > /tmp/ps5wl-build.log 2>&1; echo rc=$?; tail -3 /tmp/ps5wl-build.log', 3000)
    else:
        out = 'rc=0 PS5WL_BUILT (already installed)'
    q.check('hot-ps5wl-built', 'rc=0' in out and ('PS5WL_BUILT' in out), out[-800:])


def start_outer(q, step):
    """Start the outer compositor on the bridge's server directory as wayland-0 (its own process group: the kill takes the group), wait until the socket exists."""
    if OUTER == 'sway':
        cb.start_sway(q, step)
        return
    q.mgmt(step, f'id {cb.SWAY_USER} >/dev/null 2>&1 || pw useradd -n {cb.SWAY_USER} -m -s /bin/sh; rm -f {cb.SERVER_DIR}/wayland-0 {cb.SERVER_DIR}/wayland-0.lock; '
                 f'nohup su -m {cb.SWAY_USER} -c "cd /opt/ps5wl && env XDG_RUNTIME_DIR={cb.SERVER_DIR} WLR_RENDERER=pixman XKB_CONFIG_ROOT=/usr/local/share/X11/xkb LD_LIBRARY_PATH=/opt/ps5wl/lib {PS5WL_FREEBSD} -b headless -d wayland-0" '
                 f'</dev/null >/tmp/ps5wl.log 2>&1 & echo $! > /tmp/ps5wl.pid; '
                 f'for i in 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16 17 18 19 20; do if test -S {cb.SERVER_DIR}/wayland-0; then exit 0; fi; sleep 0.25; done; cat /tmp/ps5wl.log; exit 1')


def kill_outer(q, step, sig='KILL'):
    if OUTER == 'sway':
        cb.kill_sway(q, step, sig)
    else:
        q.run(step, f'kill -{sig} $(cat /tmp/ps5wl.pid) 2>/dev/null; pkill -{sig} -x ps5wl 2>/dev/null; sleep 0.5; true', required=False)


def outer_vkcube(q, step, frames, limit):
    """vkcube on the Venus device, presenting directly to the outer compositor through the bridge socket (default WSI: dma-buf).  Prints the B9_VKCUBE rows b9-guest.sh prints."""
    idx = STATE.get('gpu_index', 0)
    return q.as_user(step, 'C=$(command -v vkcube-wayland || echo "vkcube --wsi wayland"); mkdir -p /tmp/hot; '
                           f'WAYLAND_DISPLAY={BRIDGE_SOCKET} timeout {limit} $C --gpu_number {idx} --c {frames} > /tmp/hot/outer-vkcube.log 2>&1; rc=$?; '
                           f'echo "B9_VKCUBE rc=$rc display={BRIDGE_SOCKET} gpu_index={idx} frames={frames} cmd=\\"$C\\""; '
                           'grep -i "selected gpu" /tmp/hot/outer-vkcube.log | head -2 | sed "s/^/B9_VKCUBE_GPU /"; tail -4 /tmp/hot/outer-vkcube.log; [ $rc = 0 ]', limit + 60, required=False)


def kill_command(servers, sig):
    """FreeBSD side: signal SIG to the process group of each server's pid file (its own group: every server was started by its own management shell), plus a by-name pkill, then report what is left."""
    lines = ['self=$(ps -o pgid= -p $$ | tr -d " ")']
    for name in servers:
        pidfile, procs = SERVER_PROCS[name]
        lines.append(f'pg=$(ps -o pgid= -p "$(cat {pidfile} 2>/dev/null)" 2>/dev/null | tr -d " "); '
                     f'if [ -n "$pg" ] && [ "$pg" != "$self" ] && [ "$pg" -gt 1 ]; then kill -{sig} -- -"$pg" 2>/dev/null; fi')
        lines += [f'pkill -{sig} -x {proc} 2>/dev/null' for proc in procs]
    lines.append('sleep 0.4')
    lines += [f'echo "HOT_LEFT {proc}=$(pgrep -x {proc} | tr "\\n" ",")"' for name in servers for proc in SERVER_PROCS[name][1]]
    return '; '.join(lines) + '; true'


def left_over(text):
    return {m.group(1): m.group(2) for m in re.finditer(r'^HOT_LEFT (\S+)=(\S*)$', text, re.M) if m.group(2)}


def host_command(ctl):
    """One FreeBSD shell script: status, bridge, gpu, snd, snapshot core (vmproj_live), the kproc's descriptor count, wired pages, M_LKL."""
    c = shlex.quote(ctl)
    return (f'{c} status; {c} bridge stats; {c} gpu stats; {c} snd stats; {c} snapshot core; '
            'p=$(ps -axo pid,comm | awk \'$2=="lkl"{print $1; exit}\'); echo "HOT_FDS $(procstat -f $p 2>/dev/null | wc -l | tr -d " ")"; '
            'echo "HOT_WIRE $(sysctl -n vm.stats.vm.v_wire_count)"; vmstat -m | awk \'$1=="lkl" {print "HOT_MLKL " $2 " " $3}\'; '
            # where the wired pages are (diagnostic columns of the series): user-wired pages, the buffer cache, all malloc types (K), all UMA zones (bytes)
            'echo "HOT_VM user_wire=$(sysctl -n vm.stats.vm.v_user_wire_count 2>/dev/null) bufspace=$(sysctl -n vfs.bufspace 2>/dev/null) '
            'malloc_k=$(vmstat -m | awk \'NR>1 {v=$3; sub(/K/, "", v); t+=v} END {print t+0}\') uma_bytes=$(vmstat -z | awk -F\'[:,]\' \'NR>1 {t+=$2*$4} END {printf "%d", t}\')"; true')


def parse_measure(text):
    """The rows of host_command: {status, bridge, gpu, snd, core, fds, wire, mlkl_inuse, mlkl_k}."""
    rows = common.objects(text)
    out = dict(status=next((r for r in rows if r.get('operation') == 'status'), {}), bridge=next((r for r in rows if r.get('operation') == 'bridge'), {}),
               gpu=gpu_row(rows), snd=next((r for r in rows if r.get('operation') == 'snd'), {}), core=next((r for r in rows if 'mm_vmproj_live' in r), {}))
    if isinstance(out['snd'].get('stats'), dict):
        out['snd'] = {**out['snd'], **out['snd']['stats']}
    for key, pattern in (('fds', r'^HOT_FDS (\d+)'), ('wire', r'^HOT_WIRE (\d+)')):
        found = re.search(pattern, text, re.M)
        out[key] = int(found.group(1)) if found else None
    out['vm'] = {k: int(v) for k, v in re.findall(r'(\w+)=(\d+)', (re.search(r'^HOT_VM (.*)$', text, re.M) or [None, ''])[1])}
    found = re.search(r'^HOT_MLKL (\d+) (\d+)K?', text, re.M)
    out['mlkl_inuse'], out['mlkl_k'] = (int(found.group(1)), int(found.group(2))) if found else (None, None)
    return out


def measure(q, step):
    """The counters of one moment (the FreeBSD side) and PID 1's memfd count (the guest: systemd keeps its own fd store, FreeBSD shared-memory objects that are not the session's)."""
    out = q.run(step, host_command(q.ctl_path), 120, required=False)
    m = parse_measure(out.get('stdout', ''))
    pid1 = q.gssh(step + '-pid1', "sudo -n sh -c 'ls -l /proc/1/fd 2>/dev/null | grep -c memfd'", 30, required=False).strip().splitlines()
    m['pid1_memfds'] = int(pid1[-1]) if pid1 and pid1[-1].isdigit() else 0
    return m


def wired_net(m):
    """v_wire_count minus the buffer cache's pages (vfs.bufspace / 4096) when the series has it."""
    if m.get('wire') is None:
        return None
    return m['wire'] - (m.get('vm', {}).get('bufspace') or 0) // 4096


def strictly_increasing(values, minimum=0):
    """A series that grows at every judged step AND by more than MINIMUM in all (a few bytes of noise in the right order is not a trend)."""
    return len(values) >= 3 and all(b > a for a, b in zip(values, values[1:])) and values[-1] - values[0] > minimum


def leak_rows(m, base, history=()):
    """{row: (ok, details)} comparing a settled measurement M with the baseline BASE."""
    b, bb, g, gb, s, sb, c, cb_ = m['bridge'], base['bridge'], m['gpu'], base['gpu'], m['snd'], base['snd'], m['core'], base['core']
    extra = max(0, m['pid1_memfds'] - base['pid1_memfds'])
    st, sb_status = m['status'], base['status']

    def le(a, limit):
        return a is not None and a <= limit
    rows = {
        'hot-leak-bridge': (all(x in b for x in ('window_slots', 'window_objs', 'conns_live', 'upcalls_armed', 'relays_live'))
                            and le(b['window_slots'], bb.get('window_slots', 0) + extra) and le(b['window_objs'], bb.get('window_objs', 0) + extra) and le(b['conns_live'], bb.get('conns_live', 0))
                            and le(b['upcalls_armed'], bb.get('upcalls_armed', 0)) and le(b['relays_live'], bb.get('relays_live', 0)),
                            dict(now={k: b.get(k) for k in ('window_slots', 'window_objs', 'conns_live', 'upcalls_armed', 'relays_live')}, base={k: bb.get(k) for k in ('window_slots', 'window_objs', 'conns_live', 'upcalls_armed', 'relays_live')},
                                 pid1_memfds_extra=extra)),
        'hot-leak-gpu': (all(g.get(k) is not None and g.get(k) == gb.get(k) for k in ('ctx_live', 'blobs_live', 'blobs_mapped_live', 'fences_pending')),
                         dict(now={k: g.get(k) for k in ('ctx_live', 'blobs_live', 'blobs_mapped_live', 'fences_pending')}, base={k: gb.get(k) for k in ('ctx_live', 'blobs_live', 'blobs_mapped_live', 'fences_pending')})),
        'hot-leak-snd': (s.get('streams_live') is not None and s.get('streams_live') == sb.get('streams_live'), dict(now=s.get('streams_live'), base=sb.get('streams_live'))),
        'hot-leak-vmproj': (c.get('mm_vmproj_live') is not None and le(c['mm_vmproj_live'], cb_.get('mm_vmproj_live', 0) + VMPROJ_TOL) and le(c.get('mm_attached'), cb_.get('mm_attached', 0) + VMPROJ_TOL)
                            and le(c.get('proc_live'), cb_.get('proc_live', 0) + VMPROJ_TOL) and le(c.get('linux_user_tasks'), cb_.get('linux_user_tasks', 0) + VMPROJ_TOL),
                            dict(now={k: c.get(k) for k in ('mm_vmproj_live', 'mm_attached', 'proc_live', 'linux_user_tasks')}, base={k: cb_.get(k) for k in ('mm_vmproj_live', 'mm_attached', 'proc_live', 'linux_user_tasks')},
                                 tolerance=VMPROJ_TOL)),
        # v_wire_count includes the FreeBSD buffer cache (vfs.bufspace: wired, shrinks and grows with the guest image's file traffic, a 3.6k-page DROP was seen); the plan's +-64 pages is judged on the
        # wired pages NET of the buffer cache, the raw counts stay in the row.  A LEAK is growth: pages given back (a drop of ~400 pages was seen after a settle) never fail the row
        'hot-leak-wired': (m['wire'] is not None and base['wire'] is not None and wired_net(m) - wired_net(base) <= WIRED_PAGES,
                           dict(now=m['wire'], base=base['wire'], now_net=wired_net(m), base_net=wired_net(base), bufspace_now=m.get('vm', {}).get('bufspace'), bufspace_base=base.get('vm', {}).get('bufspace'), pages=WIRED_PAGES)),
        'hot-leak-mlkl': (m['mlkl_inuse'] is not None and m['mlkl_k'] is not None and abs(m['mlkl_inuse'] - base['mlkl_inuse']) <= MLKL_TOL_ENTRIES and abs(m['mlkl_k'] - base['mlkl_k']) <= MLKL_TOL_KB * 1024
                          and not strictly_increasing([h[0] for h in history] + [m['mlkl_inuse']], MLKL_TOL_ENTRIES // 4) and not strictly_increasing([h[1] for h in history] + [m['mlkl_k']], MLKL_TOL_KB * 256),
                          dict(entries=dict(now=m['mlkl_inuse'], base=base['mlkl_inuse'], tol=MLKL_TOL_ENTRIES), bytes=dict(now=m['mlkl_k'], base=base['mlkl_k'], tol=MLKL_TOL_KB * 1024),
                               series_entries=[h[0] for h in history] + [m['mlkl_inuse']], series_bytes=[h[1] for h in history] + [m['mlkl_k']])),
        'hot-leak-kproc-fds': (le(m['fds'], (base['fds'] or 0) + FD_SLACK), dict(now=m['fds'], base=base['fds'], slack=FD_SLACK)),
        'hot-leak-nkthread': (st.get('nkthread') is not None and le(st['nkthread'], sb_status.get('nkthread', 0) + NKTHREAD_TOL) and le(st.get('nupcall'), sb_status.get('nupcall', 0)),
                              dict(now=dict(nkthread=st.get('nkthread'), nupcall=st.get('nupcall')), base=dict(nkthread=sb_status.get('nkthread'), nupcall=sb_status.get('nupcall')), tolerance=NKTHREAD_TOL)),
    }
    return rows


def counters_of(m):
    """The raw numbers of a measurement, for the ledger (the per-cycle series)."""
    b, g, c, st = m['bridge'], m['gpu'], m['core'], m['status']
    return dict(vmproj_live=c.get('mm_vmproj_live'), attached=c.get('mm_attached'), wire_pages=m['wire'], mlkl_inuse=m['mlkl_inuse'], mlkl_mem=m['mlkl_k'], kproc_fds=m['fds'], nkthread=st.get('nkthread'),
                nupcall=st.get('nupcall'), proc_live=c.get('proc_live'), linux_user_tasks=c.get('linux_user_tasks'), vm=m.get('vm'), mem_wired_bytes=st.get('mem_wired_bytes'), pid1_memfds=m['pid1_memfds'], snd_streams=m['snd'].get('streams_live'),
                bridge={k: b.get(k) for k in ('window_slots', 'window_objs', 'conns_live', 'upcalls_armed', 'relays_live')},
                gpu={k: g.get(k) for k in ('ctx_live', 'blobs_live', 'blobs_mapped_live', 'fences_pending')},
                core={k: v for k, v in c.items() if k.startswith(('proc_', 'linux_', 'mm_', 'vec_ext'))})


def wire_probe_command(ctl):
    return f'{shlex.quote(ctl)} bridge stats 2>/dev/null | grep "\\"operation\\""; echo "HOT_WP_SHM $(posixshmcontrol ls 2>/dev/null | tail -n +2 | wc -l | tr -d " ")"; ' + WIRE_PROBE


WIRE_PROBE = ('W=$(sysctl -n vm.stats.vm.v_wire_count); B=$(sysctl -n vfs.bufspace); '
              'echo "HOT_WP W=$W B=$B'
              ' PT=$(sysctl -n vm.stats.vm.v_pt_page_count 2>/dev/null) KP=$(sysctl -n vm.stats.vm.v_kernel_pages 2>/dev/null) UW=$(sysctl -n vm.stats.vm.v_user_wire_count 2>/dev/null)'
              ' ACT=$(sysctl -n vm.stats.vm.v_active_count) INACT=$(sysctl -n vm.stats.vm.v_inactive_count) LAUNDRY=$(sysctl -n vm.stats.vm.v_laundry_count) FREE=$(sysctl -n vm.stats.vm.v_free_count)'
              ' PVP=$(sysctl -n vm.pmap.pv_page_count 2>/dev/null) PTP=$(sysctl -n vm.pmap.pt_page_count 2>/dev/null)"; '
              'p=$(ps -axo pid,comm | awk \'$2=="lkl"{print $1; exit}\'); '
              'echo "HOT_WP_LKL threads=$(procstat -t $p 2>/dev/null | tail -n +2 | wc -l | tr -d " ") vmentries=$(procstat -v $p 2>/dev/null | tail -n +2 | wc -l | tr -d " ") '
              'vmres=$(procstat -v $p 2>/dev/null | tail -n +2 | awk \'{r+=$4} END {print r+0}\') lklprocs=$(ps -axo ppid | awk -v p=$p \'$1==p {n++} END {print n+0}\') '
              'nproc=$(ps -ax | wc -l | tr -d " ")"; '
              'vmstat -o 2>/dev/null | awk \'NR>1 && $3+0>=2000 {printf "%s:%s ", $1, $3}\' | sed "s/^/HOT_WP_OBJ /"; echo')


def wire_probe(q, log, phase):
    """FreeBSD memory counters after a phase of the cycle (localises which phase adds wired pages): v_wire_count, the buffer cache, page-table / kernel / user-wired pages, the page queues, pv/pt pages,
    the lkl kproc's thread count, vm map entries and resident pages, its child processes, and the big VM objects.  Kept in the cycle row as wire_phases."""
    try:
        out = q.mgmt(f'hot-wire-{phase}', wire_probe_command(q.ctl_path), 60)
    except (common.Failure, subprocess.SubprocessError, OSError):
        return
    found = re.search(r'^HOT_WP (.*)$', out, re.M)
    if not found:
        return
    values = {k: int(v) for k, v in re.findall(r'(\w+)=(\d+)', found.group(1))}
    lkl = {k: int(v) for k, v in re.findall(r'(\w+)=(\d+)', (re.search(r'^HOT_WP_LKL (.*)$', out, re.M) or [None, ''])[1])}
    objs = (re.search(r'^HOT_WP_OBJ (.*)$', out, re.M) or [None, ''])[1].split()
    bridge = next((r for r in common.objects(out) if r.get('operation') == 'bridge'), {})
    shm = re.search(r'^HOT_WP_SHM (\d+)', out, re.M)
    log.setdefault('wire_phases', []).append(dict(phase=phase, wire=values.get('W'), bufcache_pages=(values.get('B') or 0) // 4096, other=(values.get('W') or 0) - (values.get('B') or 0) // 4096,
                                                  vm={k.lower(): v for k, v in values.items() if k not in ('W', 'B')}, lkl=lkl, objects=objs[:24],
                                                  bridge={k: v for k, v in bridge.items() if k.startswith(('window_', 'conns_', 'rights_', 'relays_live'))}, posix_shm_objects=int(shm.group(1)) if shm else None))


def fbsd_dump(q, tag):
    """The FreeBSD side's whole memory picture at one moment (page counters, pmap, kmem, every UMA zone, every malloc type): diff two of them to attribute a change of v_wire_count.  The text is the
    stdout of the command row of this step in the ledger."""
    q.run(f'hot-{tag}-fbsd-dump', 'sysctl vm.stats.vm vm.pmap vm.kmem_size vm.kmem_map_size vm.kmem_map_free vfs.bufspace vfs.numvnodes vfs.freevnodes kern.ipc.numopensockets 2>&1; '
          'echo ---zones; vmstat -z; echo ---malloc; vmstat -m; echo ---objects; vmstat -o 2>&1 | head -60; echo ---shm; posixshmcontrol ls 2>&1 | head -60; echo ---swap; swapinfo 2>&1; sysctl vm.swap_reserved vm.swap_total vm.stats.vm.v_swappgsout 2>&1; echo ---lkl-resident; ps -axo pid,rss,vsz,comm | grep -w lkl; echo ---procs; ps -axo pid,rss,vsz,nlwp,comm | sort -k2 -n -r | head -25', 120, required=False)


def task_census(q, tag, tasks, baseline=False):
    """Which guest tasks exist: state/command counts, zombies, children of PID 1, the thread total, and (after the baseline) every task whose pid is NEW since the baseline: the evidence when
    `linux_user_tasks` (snapshot core) differs between two moments.  BASELINE: also saves the pid list the later censuses diff against."""
    keep = 'ps -eo pid= > /tmp/hot-census.base; ' if baseline else ''
    census = q.gssh(f'hot-{tag}-census', keep + "ps -eo stat=,comm= | sort | uniq -c | sort -rn | head -40; "
                    "echo --- zombies; ps -eo pid=,ppid=,stat=,etimes=,comm= | awk '$3 ~ /^Z/' | head -40; "
                    "echo --- children of pid 1 \\(not kernel threads\\); ps -eo pid=,ppid=,stat=,etimes=,comm= | awk '$2 == 1 && $1 > 2' | head -40; "
                    "echo --- pids new since the baseline; ps -eo pid=,ppid=,stat=,etimes=,nlwp=,comm= | awk 'NR == FNR { b[$1] = 1; next } !($1 in b)' /tmp/hot-census.base - | head -60; "
                    "echo --- totals; ps -eo pid= | wc -l; ps -eo nlwp= | awk '{ t += $1 } END { print \"threads=\" t }'; ls -d /proc/[0-9]*/task/* 2>/dev/null | wc -l", 60, required=False)
    q.emit(dict(kind='diagnostic', step=f'hot-{tag}-task-census', output=census[-7000:], linux_user_tasks=tasks))


def settle(q, tag, base):
    """Drop the guest's page cache (a clean start for every measurement), let it settle 5 s, then measure until every leak row holds or SETTLE_S passed (a stopped session's processes are reaped
    asynchronously); returns (measurement, rows).  BASE None: one measurement, no rows (the warm-up and the baseline)."""
    hot(q, f'hot-{tag}-drop-caches', 'drop-caches', limit=120)
    time.sleep(5.0)
    deadline = time.monotonic() + SETTLE_S
    previous = None
    while True:
        m = measure(q, f'hot-{tag}-measure')
        if base is None:
            # the warm-up's last session is still being reaped: take the baseline only when two measurements 8 s apart agree on the live Linux tasks / projections
            key = (m['core'].get('mm_vmproj_live'), m['core'].get('proc_live'), m['core'].get('linux_user_tasks'))
            if previous == key or time.monotonic() >= deadline or tag != 'baseline':
                return m, None
            previous = key
            time.sleep(8.0)
            continue
        rows = leak_rows(m, base, STATE.get('mlkl_hist', ()))
        if all(ok for ok, _ in rows.values()) or time.monotonic() >= deadline:
            return m, rows
        time.sleep(4.0)


# ---------------------------------------------------------------------------------------------------------------------------------------------------------------------------------
# sessions
# ---------------------------------------------------------------------------------------------------------------------------------------------------------------------------------
def start_session(q, tag):
    """A new login session of the nested desktop, started the way the controller does (SPAWN of systemd-run -p PAMName=login).  Returns dict(sid, display, seconds) or None (reason in the ledger)."""
    started = time.monotonic()
    q.gssh(f'hot-{tag}-session-clean', f'sudo -n systemctl stop {cs.SESSION_UNIT}.service 2>/dev/null; sudo -n systemctl reset-failed {cs.SESSION_UNIT}.service 2>/dev/null; '
           'sudo -n rm -f /tmp/session.log /tmp/session.*.pid; true', 60, required=False)
    session_sh = WESTON_SESSION_SH if SESSION_TYPE == 'weston' else b9m.B9_SESSION_SH
    setenv = [f'--setenv=WAYLAND_DISPLAY={cs.BRIDGE_GUEST}', '--setenv=XDG_SESSION_TYPE=wayland', '--setenv=XDG_SESSION_CLASS=user', '--setenv=XDG_SESSION_DESKTOP=KDE']
    try:
        pid = q.spawn(f'hot-{tag}-session-spawn', '/usr/bin/systemd-run', f'--uid={USER}', '-p', 'PAMName=login', '--collect', f'--unit={cs.SESSION_UNIT}', *setenv, '/bin/sh', session_sh, console=True)
        q.wait(f'hot-{tag}-session-spawn', pid, expected_status=None)
    except common.Failure as error:
        q.emit(dict(kind='diagnostic', step=f'hot-{tag}-session-spawn-failed', error=str(error)[-600:]))
        return None
    sid = ''
    deadline = time.monotonic() + 90
    while time.monotonic() < deadline and not sid:
        listing = q.gssh(f'hot-{tag}-session-list', "grep -m1 '^XDG_SESSION_ID=' /tmp/session.log 2>&1; loginctl list-sessions --no-legend", 30, required=False)
        for line in listing.splitlines():
            if line.startswith('XDG_SESSION_ID='):
                sid = line.split('=', 1)[1].strip()
        if not sid:
            time.sleep(3)
    if not sid:
        q.emit(dict(kind='diagnostic', step=f'hot-{tag}-no-session-id', output=q.gssh(f'hot-{tag}-session-diag', 'tail -30 /tmp/session.log; journalctl -u lkl-session --no-pager 2>&1 | tail -15', 60, required=False)[-3000:]))
        return None
    b9m.SESSION.clear()
    if SESSION_TYPE == 'plasma':
        env_lines = q.gssh(f'hot-{tag}-session-env', "grep -E '^DBUS_SESSION_BUS_ADDRESS=' /tmp/session.log | head -2", 30, required=False)
        bus = re.search(r'^DBUS_SESSION_BUS_ADDRESS=(\S+)', env_lines, re.M)
        uid = q.gssh(f'hot-{tag}-uid', f'id -u {USER}', 30, required=False).strip()
        if bus and bus.group(1) != f'unix:path=/run/user/{uid}/bus':
            b9m.SESSION['dbus'] = bus.group(1)
    display = ''
    deadline = time.monotonic() + DESKTOP_WAIT
    while True:
        out = b9m.b9(q, f'hot-{tag}-desktop-poll', 'procs', 'nested', limit=60)
        pids = b9m.proc_pids(out)
        found = re.search(r'B9_NESTED display=(\S+)', out)
        display = found.group(1) if found else ''
        weston = bool(hot_desktop_weston(q, f'hot-{tag}-weston-poll')) if SESSION_TYPE == 'weston' else False
        if display and ((SESSION_TYPE == 'weston' and weston) or (SESSION_TYPE == 'plasma' and pids.get('kwin_wayland') and pids.get('plasmashell'))):
            if SESSION_TYPE == 'weston':
                time.sleep(WESTON_SETTLE_S)          # the nested weston's output window on the outer compositor needs a moment before a client can create a swapchain
            break
        if time.monotonic() > deadline:
            q.emit(dict(kind='diagnostic', step=f'hot-{tag}-desktop-timeout', output=q.gssh(f'hot-{tag}-desktop-diag', 'tail -40 /tmp/session.log', 30, required=False)[-3000:], pids=pids, display=display))
            return None
        time.sleep(3 if SESSION_TYPE == 'weston' else 15)
    return dict(sid=sid, display=display, seconds=round(time.monotonic() - started, 1))


def hot_desktop_weston(q, step):
    return parse_status(hot(q, step, 'status', limit=60))['desktop'].get('weston')


def logout_session(q, tag, sid):
    """terminate-session, the session unit and the user manager (its PipeWire / desktop daemons keep memfds), bounded wait for the desktop to go."""
    which = f'loginctl terminate-session {sid}; ' if sid else ''
    q.gssh(f'hot-{tag}-logout', f'sudo -n {which.rstrip("; ") or "true"}; sleep 2; sudo -n systemctl stop {cs.SESSION_UNIT}.service; sudo -n systemctl stop user@$(id -u {USER}).service; '
           f'sudo -n pkill -KILL -u {USER} -x "weston|kwin_wayland|plasmashell|Xwayland|vkcube|pipewire|wireplumber"; sleep 1; loginctl list-sessions --no-legend', 180, required=False)
    deadline = time.monotonic() + 60
    left = ''
    while True:
        left = q.gssh(f'hot-{tag}-after-logout', f'pgrep -u {USER} -a "weston|kwin_wayland|plasmashell|Xwayland" || true', 30, required=False).strip()
        if not left or time.monotonic() > deadline:
            return not left
        time.sleep(3)


# ---------------------------------------------------------------------------------------------------------------------------------------------------------------------------------
# the load
# ---------------------------------------------------------------------------------------------------------------------------------------------------------------------------------
LOAD_NAMES = ('vkcube', 'gears', 'shm', 'blob', 'snd')


def load_commands(display, gpu_index):
    """{name: argv} of the load programs (hot-guest.sh spawn NAME ARGV...)."""
    cube = ('if command -v vkcube-wayland >/dev/null 2>&1; then C=vkcube-wayland; else C="vkcube --wsi wayland"; fi; '
            'exec env WAYLAND_DISPLAY=$0 ' + ' '.join(f'{k}={v}' for k, v in WSI_ENV.items()) + ' $C --gpu_number $1 --c 100000000')
    gears = ('for b in es2gears_wayland es2gears_wayland.x86_64-linux-gnu; do command -v $b >/dev/null 2>&1 && exec env WAYLAND_DISPLAY=$0 LIBGL_ALWAYS_SOFTWARE=1 GALLIUM_DRIVER=llvmpipe $b; done; '
             'echo no es2gears_wayland >&2; exit 127')
    commands = {
        'vkcube': ['bash', '-c', cube, BRIDGE_SOCKET if OUTER == 'ps5wl' else display, str(gpu_index)],
        'gears': ['bash', '-c', gears, display],
        'shm': [WLK, BRIDGE_SOCKET, '--hold-ms', '3600000'],
        'blob': ['env', *VENUS_ENV.split(), VK_COMPUTE, SPV, '100000000', str(BLOB_MIB)],
        'snd': ['sudo', '-n', SND_PROBE, 'hot', 'streaming', 'reopen'],
    }
    if LOADS:
        commands = {name: argv for name, argv in commands.items() if name in LOADS}
    if DXVK_CMD:
        commands['dxvk'] = ['bash', '-c', 'exec env WAYLAND_DISPLAY=$0 bash -c "$1"', display, DXVK_CMD]
    return commands


def vkcube_diag(q, tag):
    """What the desktop and vkcube said when vkcube could not run (a swapchain assertion, a lost connection ...)."""
    out = q.gssh(f'hot-{tag}-vkcube-diag', f'tail -25 /tmp/session.log; echo --- vkcube load output; tail -c 1500 {HOT_DIR}/vkcube.out 2>&1; echo --- vkcube.log; tail -c 1500 /tmp/b9-load/vkcube.log 2>&1; '
                 f'echo --- weston; pgrep -u {USER} -a weston; ls -l /run/user/$(id -u {USER}) 2>&1 | head', 60, required=False)
    q.emit(dict(kind='diagnostic', step=f'hot-{tag}-vkcube-diag', output=out[-5000:]))
    # bisect a swapchain failure: what the nested compositor advertises, the same program on the software device, and the Venus run with the driver's and the protocol's own debug output
    if STATE.get('bisected'):
        return
    STATE['bisected'] = True
    idx = STATE.get('gpu_index', 0)
    wsi = q.as_user(f'hot-{tag}-vkcube-bisect', 'D=$(ls $XDG_RUNTIME_DIR | grep "^wayland-[0-9]*$" | head -1); export WAYLAND_DISPLAY=$D; '
                    'if command -v vkcube-wayland >/dev/null; then C=vkcube-wayland; else C="vkcube --wsi wayland"; fi; '
                    'echo "--- weston-info ($D)"; timeout 20 weston-info 2>&1 | grep -E "interface|width|height|format" | head -40; '
                    f'echo "--- software device (gpu_number {1 - idx if idx in (0, 1) else 1})"; timeout 60 $C --gpu_number {1 - idx if idx in (0, 1) else 1} --c 3 2>&1 | tail -4; echo "rc=$?"; '
                    f'echo "--- venus default WSI"; VN_DEBUG=init,result,wsi timeout 60 $C --gpu_number {idx} --c 3 2>&1 | tail -12; echo "rc=$?"; '
                    f'echo "--- venus software WSI (MESA_VK_WSI_DEBUG=sw)"; VN_DEBUG=init,result,wsi MESA_VK_WSI_DEBUG=sw timeout 60 $C --gpu_number {idx} --c 3 2>&1 | tail -12; echo "rc=$?"', 300, required=False)
    q.emit(dict(kind='diagnostic', step=f'hot-{tag}-vkcube-bisect', output=wsi[-9000:]))


def start_loads(q, display, gpu_index):
    hot(q, 'hot-load-clean', 'stop-loads', 'prep', 'snd-clean', limit=60)
    for name, argv in load_commands(display, gpu_index).items():
        hot(q, f'hot-load-{name}', f'spawn {name} {shlex.join(argv)}', limit=60)


def read_load(q, step, name):
    return hot(q, step, f'out {name}', limit=60)


# ---------------------------------------------------------------------------------------------------------------------------------------------------------------------------------
# one cycle
# ---------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------
def expected_dead(servers):
    names = set()
    desktop = False
    if 'wayland' in servers:
        names |= {'vkcube', 'gears', 'shm'} | ({'dxvk'} if DXVK_CMD else set())
        desktop = True
    if 'gpu' in servers:
        names |= {'vkcube', 'blob'} | ({'dxvk'} if DXVK_CMD else set())
    return names, desktop


def watch_window(q, tag, servers, t_kill, window):
    """Poll the guest until everything that must die has, and at least OBSERVE_S, or until the window plus slack passed.  Per program: seconds after the kill at which it ended (the guest's own
    exit timestamp against the poll's arrival), the desktop's own time, every sample of tasks in D."""
    names, want_desktop = expected_dead(servers)
    deadline = t_kill + max(window + SLACK_S, DESKTOP_EXIT_S if want_desktop else 0)
    first_dead, desktop_gone, samples, polls = {}, None, [], 0
    while True:
        polls += 1
        status = parse_status(hot(q, f'hot-{tag}-window-{polls}', 'status', limit=60))
        arrived = time.monotonic()
        status['t'] = arrived
        samples.append(sample_of(status, arrived))
        for name, proc in status['procs'].items():
            if not proc['alive'] and name not in first_dead:
                first_dead[name] = round(max(0.0, arrived - t_kill - (proc['age'] or 0.0)), 2)
        if status['ok'] and not desktop_up(status) and desktop_gone is None:
            desktop_gone = round(arrived - t_kill, 2)
        satisfied = names <= set(first_dead) and (desktop_gone is not None or not want_desktop)
        if (satisfied and arrived - t_kill >= OBSERVE_S) or arrived > deadline:
            return dict(last=status, first_dead=first_dead, desktop_gone=desktop_gone, samples=samples, polls=polls, window=window, elapsed=round(arrived - t_kill, 2))
        time.sleep(0.2)


def kill_servers(q, tag, servers, sig):
    """Kill the group of each server; a SIGTERM that did not end a process after 2 s is escalated (and the row fails)."""
    t_kill = time.monotonic()                # taken BEFORE the ssh connect: the windows below are judged conservatively (the signal is sent about 0.5 s later)
    out = q.mgmt(f'hot-{tag}-kill-{sig.lower()}', kill_command(servers, sig), 60)
    left = left_over(out)
    escalated = False
    if left:
        time.sleep(2.0)
        left = left_over(q.mgmt(f'hot-{tag}-kill-check', kill_command(servers, sig), 60))
        if left:
            escalated = True
            left = left_over(q.mgmt(f'hot-{tag}-kill-escalate', kill_command(servers, 'KILL'), 60))
    return t_kill, dict(signal=sig, left=left, escalated=escalated)


def restart_servers(q, tag, servers):
    """Start each killed server again: {server: seconds until it listens (None: the start command failed)}."""
    times = {}
    for name in servers:
        started = time.monotonic()
        try:
            if name == 'wayland':
                start_outer(q, f'hot-{tag}-outer-restart')
            elif name == 'gpu':
                q.mgmt(f'hot-{tag}-venus-restart', ven.server_start_command(), 60)
            else:
                q.mgmt(f'hot-{tag}-pa-restart', snd.pa_start_command(), 120)
            times[name] = round(time.monotonic() - started, 2)
        except common.Failure as error:
            q.emit(dict(kind='diagnostic', step=f'hot-{tag}-{name}-restart-failed', error=str(error)[-600:]))
            times[name] = None
        if name == 'wayland':
            b9m.start_keyboard_keepalive(q)          # the seat has a keyboard (so a keymap to import) as soon as the outer compositor is back
    return times


def wait_snd_row(q, tag, event=None, limit=SND_DOWN_S):
    """Poll the audio probe's output for the row with `event` (or its final row when EVENT is None), keeping the D-state samples."""
    deadline = time.monotonic() + limit
    samples = []
    while True:
        out = read_load(q, f'hot-{tag}-snd-out', 'snd')
        rows = snd.parse_rows(out, 'snd_probe')
        found = next((r for r in rows if r.get('event') == event), None) if event else next((r for r in rows if r.get('mode') == 'hot' and 'event' not in r), None)
        status = parse_status(hot(q, f'hot-{tag}-snd-status', 'status', limit=60))
        samples.append(sample_of(status, time.monotonic()))
        if found or time.monotonic() > deadline:
            return found, samples
        time.sleep(2.0)


def d_watch(q, tag, seconds):
    """Keep sampling the guest for SECONDS while the servers are still down (the D-state judgement needs several samples after the window)."""
    end = time.monotonic() + seconds
    samples = []
    while time.monotonic() < end:
        status = parse_status(hot(q, f'hot-{tag}-dwatch', 'status', limit=60))
        samples.append(sample_of(status, time.monotonic()))
        time.sleep(0.5)
    return samples


def run_cycle(q, n, base):
    sig = SIGNALS[(max(n, 1) - 1) % len(SIGNALS)]
    CTX.clear()
    CTX.update(cycle=n, server=SERVER, sig=sig, **(dict(warmup=True) if n == 0 else {}))
    tag = f'c{n}'
    window = GPU_WINDOW_S if 'gpu' in KILLED else WINDOW_S
    log = dict(cycle=n, server=SERVER, sig=sig, rows={})
    # --- 1. session + load ---------------------------------------------------------------------------------------------------------------------------------------------------------
    wire_probe(q, log, 'cycle-start')
    first = start_session(q, tag + 'a')
    wire_probe(q, log, 'session-a-up')
    verdict(q, 'hot-session-up', first is not None, first)
    if first is None:
        q.emit(dict(kind='diagnostic', step=f'hot-{tag}-no-session', note='no session: the in-desktop load cannot start'))
    start_loads(q, first['display'] if first else WESTON_SOCKET, STATE['gpu_index'])
    time.sleep(LOAD_WARM_S)
    wire_probe(q, log, 'loads-warm')
    status = parse_status(hot(q, f'hot-{tag}-load-status', 'status', limit=60))
    restarts = 0
    while first and 'vkcube' in load_commands('x', 0) and not status['procs'].get('vkcube', {}).get('alive') and restarts < 2:          # the nested desktop may not be ready for a swapchain yet: restart it (recorded)
        restarts += 1
        vkcube_diag(q, f'{tag}-load-{restarts}')
        hot(q, f'hot-{tag}-vkcube-restart', f'spawn vkcube {shlex.join(load_commands(first["display"], STATE["gpu_index"])["vkcube"])}', limit=60)
        time.sleep(LOAD_WARM_S / 2)
        status = parse_status(hot(q, f'hot-{tag}-load-status-{restarts}', 'status', limit=60))
    shm_out, snd_out = read_load(q, f'hot-{tag}-shm-out', 'shm'), read_load(q, f'hot-{tag}-snd-out0', 'snd')
    load_names = set(load_commands('x', 0))
    alive = {name for name, p in status['procs'].items() if p['alive']}
    verdict(q, 'hot-load-up', load_names <= alive and desktop_up(status) and '"event":"ready"' in shm_out.replace(' ', '') and bool(last_row(snd_out, 'snd_probe', event='ready')),
            dict(vkcube_restarts=restarts, alive=sorted(alive), missing=sorted(load_names - alive), desktop=status['desktop'], shm_out=shm_out[-300:], snd_out=snd_out[-300:]))
    # --- 2. kill ---------------------------------------------------------------------------------------------------------------------------------------------------------------------
    wire_probe(q, log, 'before-kill')
    t_kill, killed = kill_servers(q, tag, KILLED, sig)
    verdict(q, 'hot-kill-effective', not killed['left'] and not killed['escalated'], killed)
    # --- 3. window -------------------------------------------------------------------------------------------------------------------------------------------------------------------
    watched = watch_window(q, tag, KILLED, t_kill, window)
    last = watched['last']
    first_dead, limit = watched['first_dead'], window + SLACK_S
    d_samples = [x for x in watched['samples'] if x['arrived'] >= t_kill + window]          # only AFTER the window
    shm_out = read_load(q, f'hot-{tag}-shm-out-after', 'shm')
    blob_out = read_load(q, f'hot-{tag}-blob-out-after', 'blob')
    evidence = dict(first_dead_s=first_dead, desktop_gone_s=watched['desktop_gone'], window_s=window, slack_s=SLACK_S, polls=watched['polls'], procs={k: v for k, v in last['procs'].items()})
    log['window'] = dict(first_dead=first_dead, desktop_gone=watched['desktop_gone'])
    if 'wayland' in KILLED:
        shm = last['procs'].get('shm', {})
        flat = shm_out.replace(' ', '')
        sigbus = '"event":"sigbus"' in flat or shm.get('rc') == '135'
        reset = '"errno":"ECONNRESET"' in flat or '"reset_seen":1' in flat          # reported by the poll loop, or by the SIGBUS handler's own recv() (the fault can come before the poll)
        eof = '"errno":"EOF"' in flat or '"eof_seen":1' in flat
        verdict(q, 'hot-wl-desktop-exits', watched['desktop_gone'] is not None and watched['desktop_gone'] <= max(limit, DESKTOP_EXIT_S) and {'vkcube', 'gears'} <= set(first_dead) and all(first_dead[k] <= limit for k in ('vkcube', 'gears')),
                evidence)
        verdict(q, 'hot-wl-shm-sigbus', sigbus and reset and not eof and first_dead.get('shm', 1e9) <= limit,
                dict(sigbus=sigbus, econnreset=reset, rc=shm.get('rc'), out=shm_out[-500:], first_dead_s=first_dead.get('shm')))
    if 'gpu' in KILLED:
        blob = last['procs'].get('blob', {})
        verdict(q, 'hot-gpu-clients-abort', 'blob' in first_dead and first_dead['blob'] <= limit and blob.get('rc') not in (None, '0') and 'vkcube' in first_dead and first_dead['vkcube'] <= limit
                and (not DXVK_CMD or first_dead.get('dxvk', 1e9) <= limit), dict(evidence, blob_rc=blob.get('rc'), blob_out=blob_out[-400:]))
    if 'audio' in KILLED:
        verdict(q, 'hot-snd-process-survives', last['procs'].get('snd', {}).get('alive') is True and last['ok'], evidence)
    if SERVER != 'all':
        # the clients of the servers that were NOT killed are undisturbed
        must_live = {'wayland': {'blob', 'snd'}, 'gpu': {'shm', 'snd', 'gears'}, 'audio': {'shm', 'blob', 'vkcube', 'gears'}}[SERVER] | ({'dxvk'} if DXVK_CMD and SERVER == 'audio' else set())
        survivors = {name for name, p in last['procs'].items() if p['alive']}
        desktop_ok = desktop_up(last) if SERVER != 'wayland' else True
        verdict(q, 'hot-isolation', last['ok'] and must_live <= survivors and desktop_ok, dict(must_live=sorted(must_live), alive=sorted(survivors), desktop=last['desktop']))
    # --- 4. the servers are down ----------------------------------------------------------------------------------------------------------------------------------------------------
    if 'wayland' in KILLED:
        out = q.as_user(f'hot-{tag}-down-wl', f'timeout 20 {WLK} {BRIDGE_SOCKET} --probe --wait-ms 4000; echo RC=$?', 60, required=False)
        row = last_row(out, 'wl_keymap_shm', mode='probe')
        took = (row or {}).get('elapsed_ms', (row or {}).get('roundtrip_ms', (row or {}).get('connect_ms')))
        verdict(q, 'hot-wl-new-session-fails', bool(row) and row.get('ok') is False and took is not None and took <= NEW_SESSION_S * 1000, dict(row=row, limit_ms=NEW_SESSION_S * 1000, out=out[-300:]))
    if 'gpu' in KILLED:
        out = q.as_user(f'hot-{tag}-down-vk', f'timeout 90 python3 {b9m.VK_HOLD} --hold 0; echo RC=$?; timeout 90 vulkaninfo --summary 2>&1 | grep -i "deviceName\\|GPU[0-9]\\|ERROR\\|fail\\|no devices\\|Segm" | head -12; '
                        'echo VKINFO_RC=${PIPESTATUS[0]}', 240, required=False)
        row = last_row(out, 'vk_hold')
        rc, vkrc = re.search(r'^RC=(\d+)', out, re.M), re.search(r'VKINFO_RC=(\d+)', out)
        venus_listed = bool(row and row.get('venus')) or bool(re.search(r'deviceName.*Venus', out))
        verdict(q, 'hot-gpu-new-vulkan-clean', bool(rc) and int(rc.group(1)) in (0, 2) and bool(vkrc) and int(vkrc.group(1)) in (0, 1) and not venus_listed and 'Segm' not in out,
                dict(rc=rc and rc.group(1), vulkaninfo_rc=vkrc and vkrc.group(1), venus_listed=venus_listed, fell_back_to_llvmpipe=bool(row and row.get('llvmpipe')), row=row, out=out[-500:]))
    down_row = None
    if 'audio' in KILLED:
        hot(q, f'hot-{tag}-snd-go', 'snd-go', limit=60)
        down_row, more = wait_snd_row(q, f'{tag}-down', event='down_done')
        d_samples += more
    d_samples += d_watch(q, tag, D_WATCH_S)
    stuck = stuck_in_d(d_samples, client_comms(KILLED))
    verdict(q, 'hot-no-d-state', not stuck, dict(stuck=stuck, samples=len(d_samples), consecutive=D_SAMPLES, span_s=D_SPAN_S, judged_comms=client_comms(KILLED),
                                                  d_seen=sorted({cw for x in d_samples for cw in x['d'].values()})[:12]))
    # --- 5. restart + recovery -----------------------------------------------------------------------------------------------------------------------------------------------------
    wire_probe(q, log, 'servers-down')
    times = restart_servers(q, tag, KILLED)
    log['restart_s'] = times
    verdict(q, 'hot-restart-5s', all(t is not None and t <= RESTART_S + RESTART_SLACK_S for t in times.values()), dict(seconds=times, limit_s=RESTART_S, ssh_slack_s=RESTART_SLACK_S))
    final = None
    if 'audio' in KILLED:
        hot(q, f'hot-{tag}-snd-go2', 'snd-go2', limit=60)
        final, _ = wait_snd_row(q, f'{tag}-final', event=None, limit=150)
        verdict(q, 'hot-snd-stream-errors', bool(final) and bool(final.get('first_error_errno') or final.get('down_start_errno') or final.get('down_prepare_errno')), dict(row=final, down_done=down_row))
        verdict(q, 'hot-snd-start-error', bool(final) and final.get('down_new_stream_errno') not in (None, 0) and final.get('down_new_stream_ms', 1e9) < 17000, dict(row=final))
        verdict(q, 'hot-snd-recovers', bool(final) and final.get('ok') is True and final.get('recover_same_fd_ok') == 1 and final.get('recover_new_fd_ok') == 1, dict(row=final))
    wire_probe(q, log, 'servers-restarted')
    hot(q, f'hot-{tag}-stop-loads', 'stop-loads', limit=60)
    wire_probe(q, log, 'loads-stopped')
    logout_session(q, tag + 'a', first['sid'] if first else '')
    wire_probe(q, log, 'session-a-logged-out')
    second = start_session(q, tag + 'b')
    wire_probe(q, log, 'session-b-up')
    probe = q.as_user(f'hot-{tag}-up-wl', f'timeout 30 {WLK} {BRIDGE_SOCKET} --probe --wait-ms 8000; echo RC=$?', 60, required=False)
    probe_row = last_row(probe, 'wl_keymap_shm', mode='probe')
    verdict(q, 'hot-new-session', second is not None and bool(probe_row) and probe_row.get('ok') is True, dict(session=second, probe=probe_row))
    if OUTER == 'ps5wl':
        cube = outer_vkcube(q, f'hot-{tag}-vkcube', FRAMES, 240) if FRAMES else ''
    else:
        cube = b9m.b9(q, f'hot-{tag}-vkcube', f'vkcube {FRAMES} 240', limit=300, **WSI_ENV) if second and FRAMES else ''
    if (second or OUTER == 'ps5wl') and 'B9_VKCUBE rc=0' not in cube:
        vkcube_diag(q, f'{tag}-frames')
    verdict(q, 'hot-frames-60', 'B9_VKCUBE rc=0' in cube and f'frames={FRAMES}' in cube and (OUTER != 'ps5wl' or 'IntegratedGpu' in cube), dict(frames=FRAMES, outer=OUTER, out=cube[-500:]))
    gpu = b9m.b9(q, f'hot-{tag}-gpu', 'gpu', limit=300)
    index = re.search(r'B9_GPU index=(-?\d+) name=(.*)', gpu)
    verdict(q, 'hot-vulkaninfo-venus', bool(index) and int(index.group(1)) >= 0 and 'Venus' in index.group(2), gpu[-700:])
    play_out, tone = snd.real_play(q, f'hot{n}')
    verdict(q, 'hot-audio-bit-exact', 'RC=0' in play_out and tone.get('ok') is True, dict(aplay=play_out[-300:], tone=tone))
    # --- 6. logout, then the leaks and the survivors ---------------------------------------------------------------------------------------------------------------------------------
    wire_probe(q, log, 'verified')
    logout_session(q, tag + 'b', second['sid'] if second else '')
    wire_probe(q, log, 'session-b-logged-out')
    measured, rows = settle(q, tag, base)
    wire_probe(q, log, 'settled')
    log['counters'] = counters_of(measured)
    task_census(q, tag, log['counters'].get('linux_user_tasks'))
    fbsd_dump(q, tag)
    if rows is None:
        q.emit(dict(kind='diagnostic', step=f'hot-{tag}-warmup-counters', counters=log['counters']))
    else:
        for name in LEAK_ROWS:
            ok, details = rows[name]
            verdict(q, name, ok, details)
        STATE.setdefault('mlkl_hist', []).append((measured['mlkl_inuse'], measured['mlkl_k']))
    pid1 = hot(q, f'hot-{tag}-pid1', 'pid1', limit=60)
    ctrl = hot(q, f'hot-{tag}-control', f'control-check {STATE["control"][0]} {STATE["control"][1]}', limit=60)
    one = re.search(r'HOT_PID1 comm=(\S+) start=(\d+)', pid1)
    verdict(q, 'hot-pid1-control-alive', bool(one) and one.group(1) == 'systemd' and one.group(2) == STATE['pid1_start'] and 'HOT_CONTROL alive=1 start_ok=1' in ctrl, dict(pid1=pid1[-200:], control=ctrl[-200:]))
    alive = q.core_alive(f'hot-{tag}-core')
    verdict(q, 'hot-core-alive', alive, dict(state='running' if alive else 'not running (DEAD?)'))
    log['rows'] = {name: ok for cycle, name, ok in ROWS if cycle == n}
    log['failed'] = sorted(name for name, ok in log['rows'].items() if not ok)
    q.emit(dict(kind='hotplug-cycle', step=f'hot-cycle-{n}', **log))
    CYCLE_LOG.append(log)


# ---------------------------------------------------------------------------------------------------------------------------------------------------------------------------------
# setup, the gate, the end
# ---------------------------------------------------------------------------------------------------------------------------------------------------------------------------------
def guest_packages():
    common_pkgs = 'python3 gcc libc6-dev libvulkan-dev glslang-tools wayland-utils'
    if SESSION_TYPE == 'plasma':
        return f'{b9m.BASE_PACKAGES} {b9m.PLASMA_PACKAGES} {common_pkgs}', b9m.APT_RECOMMENDS
    return f'weston vulkan-tools mesa-vulkan-drivers mesa-utils-bin alsa-utils dbus-user-session libpam-systemd {common_pkgs}', ''


def required_binaries():
    base = ['vkcube', 'vulkaninfo', 'aplay', 'python3', 'gcc', 'glslangValidator', 'sudo']
    return base + (['weston', 'weston-simple-shm'] if SESSION_TYPE == 'weston' else list(b9m.REQUIRED_BINARIES))


def build_static(q, source, remote):
    """Build a guest fixture on the workstation (static x86-64: no libraries needed in the guest) and copy it."""
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / 'fixture'
        built = subprocess.run(['cc', '-O2', '-static', '-Wall', '-Wextra', '-std=gnu11', '-o', str(exe), str(ROOT / source)], capture_output=True, text=True)
        if built.returncode != 0:
            raise common.Failure(f'build {source}: {built.stderr[-800:]}')
        q.gscp_to('scp-' + Path(source).stem, exe, remote)


def setup(q):
    q.native_server_dir_setup()
    q.run('install-outer-tools', f'env ASSUME_ALWAYS_YES=yes pkg install -y wtype{" sway grim" if OUTER == "sway" else ""}', 900)
    if OUTER == 'ps5wl':
        build_ps5wl(q)
    add = q.bridge('add-wayland', 'add', '--dir', cb.SERVER_DIR, '--name', 'wayland-0', '--guest', cs.BRIDGE_GUEST, '--mode', '0666', '--max-conn', '16')
    q.check('hot-endpoint-added', add.get('eps_live') == 1, add)
    time.sleep(2.0)
    start_outer(q, 'outer-start')
    b9m.start_keyboard_keepalive(q)
    packages, recommends = guest_packages()
    q.gssh('apt-update', 'sudo -n apt-get -o APT::Update::Error-Mode=any update', 600)
    q.gssh('install-packages', "printf '#!/bin/sh\\nexit 101\\n' | sudo -n tee /usr/sbin/policy-rc.d >/dev/null && sudo -n chmod 755 /usr/sbin/policy-rc.d; "
           f'sudo -n env DEBIAN_FRONTEND=noninteractive apt-get install -y {recommends} {packages}; rc=$?; sudo -n rm -f /usr/sbin/policy-rc.d; sudo -n systemctl mask sddm.service >/dev/null 2>&1; exit $rc', 3600)
    have = q.gssh('hot-binaries', f'for b in {" ".join(required_binaries())}; do command -v $b >/dev/null && echo "have $b" || echo "MISSING $b"; done', 60, required=False)
    q.check('hot-packages', all(f'have {b}' in have for b in required_binaries()), have)
    q.gssh('hot-quiet-guest', 'sudo -n systemctl mask --now packagekit.service >/dev/null 2>&1; sudo -n systemctl stop packagekit.service 2>/dev/null; pgrep -a packagekitd || true', 60, required=False)          # a multi-threaded daemon that exits on idle: it skews the baseline
    q.gssh('session-user-groups', f'sudo -n usermod -aG audio,video,render {USER}; id {USER}; UID_=$(id -u {USER}); sudo -n systemctl restart user@$UID_.service; sleep 3; systemctl is-active user@$UID_.service', 90)
    # --- fixtures ---
    q.gssh('hot-mkdir', f'mkdir -p {GUEST_DIR} {b9m.B9_DIR}', 30)
    q.gscp_to('scp-hot-guest.sh', ROOT / 'fixtures/desktop/hot-guest.sh', HOT_SH)
    for name in b9m.GUEST_FILES:
        q.gscp_to(f'scp-{name}', b9m.FIXTURES / name, f'{b9m.B9_DIR}/{name}')
    for source, remote in HOST_FIXTURES:
        build_static(q, source, remote)
    q.gscp_to('scp-vk_compute.c', ROOT / 'fixtures/vk_compute.c', f'{GUEST_DIR}/vk_compute.c')
    q.gscp_text('scp-comp.comp', ven.SHADER, f'{GUEST_DIR}/comp.comp')
    q.gscp_text('scp-session-script', WESTON_SESSION_SCRIPT, WESTON_SESSION_SH)
    with tempfile.TemporaryDirectory() as tmp:
        wav = Path(tmp) / 'tone.wav'
        wav.write_bytes(snd.wav_bytes(snd.tone_bytes()))
        q.gscp_to('scp-tone', wav, '/tmp/tone.wav')
    q.gssh('hot-build-vk-compute', f'cd {GUEST_DIR} && glslangValidator -V comp.comp -o comp.spv >/dev/null && gcc -O2 vk_compute.c -o vk_compute -lvulkan && '
           f'chmod 755 {HOT_SH} {WLK} {SND_PROBE} {b9m.B9_SH} {b9m.VK_HOLD} {WESTON_SESSION_SH} && ls -l {GUEST_DIR}', 300)
    built = q.gssh('hot-fixtures-ls', f'for f in {HOT_SH} {WLK} {SND_PROBE} {VK_COMPUTE} {SPV} {b9m.B9_SH} {b9m.VK_HOLD} {WESTON_SESSION_SH} /tmp/tone.wav; do test -e $f && echo "have $f" || echo "MISSING $f"; done', 30, required=False)
    q.check('hot-fixtures-built', 'MISSING' not in built and built.count('have ') == 9, built)
    q.gssh('hot-prep', 'sudo -n rm -f /tmp/session.log /tmp/session.*.pid; true', 30, required=False)
    hot(q, 'hot-guest-prep', 'prep', limit=60)
    if SESSION_TYPE == 'plasma':
        b9m.b9(q, 'b9-prep', 'prep', limit=60)
    if OUTER == 'sway':
        empty = cs.shot(q, 'shot-empty')
        q.check('hot-empty-screen', empty is not None and empty['other'] == 0, empty)
    else:
        out = q.gssh('hot-outer-globals', f'mkdir -p /tmp/hot-rt && chmod 700 /tmp/hot-rt; WAYLAND_DISPLAY={BRIDGE_SOCKET} XDG_RUNTIME_DIR=/tmp/hot-rt wayland-info 2>&1 | grep -E "zwp_linux_dmabuf_v1|wl_seat|xdg_wm_base" | head -8', 90, required=False)
        q.check('hot-outer-dmabuf', 'zwp_linux_dmabuf_v1' in out and 'xdg_wm_base' in out, out[-600:])
    gpu = b9m.b9(q, 'hot-gpu-baseline', 'gpu', limit=300)
    index = re.search(r'B9_GPU index=(-?\d+) name=(.*)', gpu)
    q.check('hot-wsi-sw-workaround', True, dict(active=bool(WSI_ENV), env=WSI_ENV, session=SESSION_TYPE, outer=OUTER,
                                                 reason='OUTER=ps5wl: the default Venus WSI (dma-buf) presents directly to the outer compositor, no workaround; OUTER=sway: the stand-in reports a GPU device type '
                                                        '(0009), the sway/nested-weston/KWin 5 parents have no linux-dmabuf, so the nested vkcube runs MESA_VK_WSI_DEBUG=sw (wl_shm); HOT_WSI_DEFAULT=1 runs the default path'))
    q.check('hot-venus-present', bool(index) and int(index.group(1)) >= 0 and 'Venus' in index.group(2), gpu[-700:])
    STATE['gpu_index'] = int(index.group(1))


def end_rows(q):
    verdict(q, 'hot-no-dead-no-panic', all(ok for cycle, name, ok in ROWS if name == 'hot-core-alive') and not [f for f in q.findings if 'panic_detected' in f['flags']],
            dict(findings=[f for f in q.findings if 'panic_detected' in f['flags']]))
    verdict(q, 'hot-witness-clean', not [f for f in q.findings if f['flags'] != ['panic_detected']], dict(findings=q.findings, note='witness_detected / assertion_detected exist on --tier 14d only'))
    pid1 = hot(q, 'hot-end-pid1', 'pid1', limit=60)
    ctrl = hot(q, 'hot-end-control', f'control-check {STATE["control"][0]} {STATE["control"][1]}', limit=60)
    one = re.search(r'HOT_PID1 comm=(\S+) start=(\d+)', pid1)
    verdict(q, 'hot-pid1-survives', bool(one) and one.group(2) == STATE['pid1_start'] and 'HOT_CONTROL alive=1 start_ok=1' in ctrl, dict(pid1=pid1[-200:], control=ctrl[-200:]))
    kill_outer(q, 'outer-stop', 'TERM')
    q.mgmt('hot-kbd-keepalive-stop', 'pkill -x wtype; true')
    verdict(q, 'end-core-alive', q.core_alive('end-core-state'), None)


def summary(q):
    per_row = {}
    for cycle, name, ok in ROWS:
        if cycle == 0:
            continue
        row = per_row.setdefault(name, dict(passed=0, failed=0, failed_cycles=[]))
        row['passed' if ok else 'failed'] += 1
        if not ok:
            row['failed_cycles'].append(cycle)
    kill_s = [c['window']['first_dead'] for c in CYCLE_LOG if c.get('window')]
    restart = [t for c in CYCLE_LOG for t in c.get('restart_s', {}).values() if t is not None]
    q.emit(dict(kind='hotplug-summary', step='hotplug-summary', server=SERVER, session=SESSION_TYPE, cycles=len(CYCLE_LOG), planned_cycles=CYCLES, rows=per_row,
                failed_rows=sorted(name for name, row in per_row.items() if row['failed']), max_restart_s=max(restart) if restart else None, window_first_dead_s=kill_s[-5:],
                findings=q.findings, counter_series=[dict(cycle=c['cycle'], **c.get('counters', {})) for c in CYCLE_LOG], baseline=counters_of(STATE['baseline'])))


def pretouch(q):
    """Row hot-pretouch: the guest touches (almost) all of its RAM once and releases it before the baseline, so the FreeBSD wired count (which follows the guest's high-water mark of touched pages: the
    core backs guest RAM lazily) is at its plateau.  The numbers (wired pages before / after, MiB touched) are the row's details.  HOT_PRETOUCH=0 skips it (the series without it is then the raw one)."""
    if not PRETOUCH:
        q.check('hot-pretouch', True, dict(skipped='HOT_PRETOUCH=0'))
        return
    before = measure(q, 'hot-pretouch-before')
    out = q.as_user('hot-pretouch-run', f'export HOT_DIR={HOT_DIR} HOT_PRETOUCH_RESERVE_MB={PRETOUCH_RESERVE_MB}; {HOT_SH} pretouch', 900, required=False)
    after = measure(q, 'hot-pretouch-after')
    found = re.search(r'HOT_PRETOUCH mb=(\d+) rc=(\d+)', out)
    q.check('hot-pretouch', bool(found) and int(found.group(2)) == 0 and int(found.group(1)) > 64,
            dict(touched_mib=found and int(found.group(1)), rc=found and int(found.group(2)), wire_pages_before=before['wire'], wire_pages_after=after['wire'], wire_growth_pages=(after['wire'] or 0) - (before['wire'] or 0), out=out[-300:]))


VM_ALLOC_WIRED = 0x20          # sys/vm/vm_page.h: a page allocated wired never goes through vm_page_wire() (v_wire_count is raised inline), so the allocators are counted too


def dtrace_script_attr():
    """The refined script: vm_page_wire / vm_page_unwire(_noq) keyed by (execname, thread name, vm_object pointer, object type, physical 64 MiB bucket).  Needs the kernel's CTF (struct vm_page); the caller falls
    back to dtrace_script() when this does not compile."""
    key = ('execname, stringof(curthread->td_name), (uint64_t)this->m->object, this->m->object != 0 ? (int)this->m->object->type : -1, (uint64_t)this->m->phys_addr >> 26')
    def probe(name, agg, func):
        return f'fbt::{name}:entry {{ this->m = (struct vm_page *)arg0; @{agg}[probefunc, {key}] = count(); }}\n'
    extras = (
        # shm_map / shm_unmap (the core's window import and release): calls and bytes by execname, the return values, the kernel-map wire/unwire/remove calls
        'fbt::shm_map:entry { @smc[execname] = count(); @sms[execname] = sum(arg1); }\n'
        'fbt::shm_map:return { @smr[(int)arg1] = count(); }\n'
        'fbt::shm_unmap:entry { @suc[execname] = count(); @sus[execname] = sum(arg2); }\n'
        'fbt::shm_unmap:return { @sur[(int)arg1] = count(); }\n'
        'fbt::vm_map_wire:entry { @vmw[execname] = count(); }\n'
        'fbt::vm_map_unwire:entry { @vmu[execname] = count(); }\n'
        'fbt::vm_map_remove:entry { @vmr[execname] = count(); }\n'
        'fbt::vm_map_wire:return { @vmwr[(int)arg1] = count(); }\n'
        'fbt::vm_map_unwire:return { @vmur[(int)arg1] = count(); }\n'
        # the kernel stacks that wire pages of the type-9 objects
        'fbt::vm_page_wire:entry /((struct vm_page *)arg0)->object != 0 && ((struct vm_page *)arg0)->object->type == 9/ { @o9stk[stack(9)] = count(); }\n'
        'fbt::vm_page_wire_mapped:entry /((struct vm_page *)arg0)->object != 0 && ((struct vm_page *)arg0)->object->type == 9/ { @o9stk[stack(9)] = count(); }\n')
    x = lambda name, agg, kind: f'printf("===X {name}===\\n"); printa("%{kind} %@d\\n", @{agg}); '
    xend = (x('shm_map_calls', 'smc', 's') + x('shm_map_bytes', 'sms', 's') + x('shm_map_ret', 'smr', 'd') + x('shm_unmap_calls', 'suc', 's') + x('shm_unmap_bytes', 'sus', 's') + x('shm_unmap_ret', 'sur', 'd')
            + x('vm_map_wire_calls', 'vmw', 's') + x('vm_map_unwire_calls', 'vmu', 's') + x('vm_map_remove_calls', 'vmr', 's') + x('vm_map_wire_ret', 'vmwr', 'd') + x('vm_map_unwire_ret', 'vmur', 'd'))
    return (probe('vm_page_wire', 'aw', 'w') + probe('vm_page_wire_mapped', 'aw', 'w') + probe('vm_page_unwire', 'au', 'u') + probe('vm_page_unwire_noq', 'au', 'u') + extras
            + 'END { printf("===ATTR_WIRE===\\n"); printa("%s|%s|%s|%d|%d|%d|%@d\\n", @aw); printf("===ATTR_UNWIRE===\\n"); printa("%s|%s|%s|%d|%d|%d|%@d\\n", @au); ' + xend
            + 'printf("===O9STK===\\n"); printa(@o9stk); printf("===END===\\n"); }\n')


def parse_dtrace_attr(text):
    """{'WIRE'|'UNWIRE': [dict(func, exec, thread, object, otype, physmb64, count)]} biggest first, from the ATTR sections."""
    out, section = {'WIRE': [], 'UNWIRE': []}, None
    for line in text.splitlines():
        if line.startswith('==='):
            section = {'ATTR_WIRE': 'WIRE', 'ATTR_UNWIRE': 'UNWIRE'}.get(line.strip('=').strip())
            continue
        parts = line.strip().split('|')
        if section and len(parts) == 7 and parts[6].isdigit():
            out[section].append(dict(func=parts[0], execname=parts[1], thread=parts[2], object=parts[3], otype=parts[4], phys64mb=parts[5], count=int(parts[6])))
    return {k: sorted(v, key=lambda x: -x['count']) for k, v in out.items()}


def dtrace_script():
    """D script for the FreeBSD 14 wire accounting (vm_wire_add/vm_wire_sub are inlined and have no fbt probes): ADD = vm_page_wire / vm_page_wire_mapped and the page allocators called with VM_ALLOC_WIRED
    (contiguous ones count their pages), SUB = vm_page_unwire / vm_page_unwire_noq.  Run with `dtrace -Z` (a probe that does not exist is skipped).  Counts are calls (pages), per kernel stack."""
    w = hex(VM_ALLOC_WIRED)
    return (f'fbt::vm_page_alloc:entry /(arg2 & {w}) != 0/ {{ @add[stack(10)] = count(); }}\n'
            f'fbt::vm_page_alloc_noobj:entry /(arg0 & {w}) != 0/ {{ @add[stack(10)] = count(); }}\n'
            f'fbt::vm_page_alloc_contig:entry /(arg2 & {w}) != 0/ {{ @addn[stack(10)] = sum(arg3); }}\n'
            f'fbt::vm_page_alloc_noobj_contig:entry /(arg0 & {w}) != 0/ {{ @addn[stack(10)] = sum(arg1); }}\n'
            'fbt::vm_page_wire:entry { @add[stack(10)] = count(); @cadd[probefunc, caller] = count(); }\n'
            'fbt::vm_page_wire_mapped:entry { @add[stack(10)] = count(); @cadd[probefunc, caller] = count(); }\n'
            'fbt::vm_page_unwire:entry { @sub[stack(10)] = count(); @csub[probefunc, caller] = count(); }\n'
            'fbt::vm_page_unwire_noq:entry { @sub[stack(10)] = count(); @csub[probefunc, caller] = count(); }\n'
            f'fbt::vm_page_alloc:entry /(arg2 & {w}) != 0/ {{ @cadd[probefunc, caller] = count(); }}\n'
            f'fbt::vm_page_alloc_noobj:entry /(arg0 & {w}) != 0/ {{ @cadd[probefunc, caller] = count(); }}\n'
            'END { printf("===ADD===\\n"); printa(@add); printa(@addn); printf("===SUB===\\n"); printa(@sub); printf("===CALLERS_ADD===\\n"); printa("%s %a %@d\\n", @cadd); '
            'printf("===CALLERS_SUB===\\n"); printa("%s %a %@d\\n", @csub); printf("===END===\\n"); }\n')


def parse_dtrace_net(text):
    """{stack: (add, sub, net)} from the output of dtrace_script(): each aggregation entry is the stack's lines followed by a line with the number."""
    sections, current = {}, None
    for line in text.splitlines():
        if line.startswith('==='):
            current = line.strip('=').strip()
            sections[current] = {}
            stack = []
            continue
        if current not in ('ADD', 'SUB'):
            continue
        stripped = line.strip()
        if not stripped:
            continue
        if re.fullmatch(r'-?\d+', stripped):
            sections[current][tuple(stack)] = sections[current].get(tuple(stack), 0) + int(stripped)
            stack = []
        else:
            stack.append(stripped)
    stacks = set(sections.get('ADD', {})) | set(sections.get('SUB', {}))
    return {st: (sections.get('ADD', {}).get(st, 0), sections.get('SUB', {}).get(st, 0), sections.get('ADD', {}).get(st, 0) - sections.get('SUB', {}).get(st, 0)) for st in stacks}


def parse_dtrace_extra(text):
    """{name: [(key, count)]} from the `===X name===` sections ("key count" lines), biggest first."""
    out, section = {}, None
    for line in text.splitlines():
        if line.startswith('===X '):
            section = line.strip('=').strip()[2:].strip()
            out[section] = []
            continue
        if line.startswith('==='):
            section = None
            continue
        parts = line.split()
        if section and len(parts) == 2 and parts[1].isdigit():
            out[section].append((parts[0], int(parts[1])))
    return {k: sorted(v, key=lambda x: -x[1]) for k, v in out.items()}


def parse_dtrace_stacks(text, section):
    """{stack tuple: count} of one stack-keyed section (stack lines followed by a count line)."""
    out, current, stack = {}, None, []
    for line in text.splitlines():
        if line.startswith('==='):
            current, stack = line.strip('=').strip(), []
            continue
        if current != section or not line.strip():
            continue
        if re.fullmatch(r'-?\d+', line.strip()):
            out[tuple(stack)] = out.get(tuple(stack), 0) + int(line.strip())
            stack = []
        else:
            stack.append(line.strip())
    return out


def parse_dtrace_callers(text):
    """{'ADD'|'SUB': [(function, caller address/symbol, count)]} from the CALLERS_ADD / CALLERS_SUB sections (`func caller count` lines), biggest first."""
    out, section = {'ADD': [], 'SUB': []}, None
    for line in text.splitlines():
        if line.startswith('==='):
            section = {'CALLERS_ADD': 'ADD', 'CALLERS_SUB': 'SUB'}.get(line.strip('=').strip())
            continue
        parts = line.split()
        if section and len(parts) == 3 and parts[2].isdigit():
            out[section].append((parts[0], parts[1], int(parts[2])))
    return {k: sorted(v, key=lambda x: -x[2]) for k, v in out.items()}


def dtrace_start(q):
    """kldload dtraceall; run the attribute script (page object / type / phys bucket, thread) when it compiles (kernel CTF present), else the stack/caller one; in the background until dtrace_stop()."""
    q.mgmt('hot-dtrace-load', 'kldload -n dtraceall 2>&1; kldstat | grep -i dtrace | head -3; dtrace -l | grep -E "vm_page_(wire|unwire|alloc)" | head -30; true', 120)
    chosen, script = 'attr', dtrace_script_attr()
    check = q.mgmt('hot-dtrace-check', f'printf %s {shlex.quote(script)} > /tmp/hot.d; if dtrace -Z -e -s /tmp/hot.d >/tmp/hot-dtrace.chk 2>&1; then echo COMPILES; else echo FAILS; fi; head -c 600 /tmp/hot-dtrace.chk', 90)
    if 'COMPILES' not in check:
        chosen, script = 'stack', dtrace_script()
        q.emit(dict(kind='diagnostic', step='hot-dtrace-attr-unavailable', output=check[-600:]))
    out = q.mgmt('hot-dtrace-start', f'printf %s {shlex.quote(script)} > /tmp/hot.d; rm -f /tmp/hot-dtrace.out; nohup dtrace -Z -q -x bufsize=64m -x aggsize=64m -x dynvarsize=64m -s /tmp/hot.d >/tmp/hot-dtrace.out '
                 '2>/tmp/hot-dtrace.err </dev/null & echo $! > /tmp/hot-dtrace.pid; sleep 6; if kill -0 $(cat /tmp/hot-dtrace.pid) 2>/dev/null; then echo running; else echo DEAD; fi; cat /tmp/hot-dtrace.err', 90)
    if 'running' not in out:
        q.emit(dict(kind='diagnostic', step='hot-dtrace-unavailable', output=out[-600:]))
        return None
    return chosen


def dtrace_stop(q, chosen):
    """SIGTERM dtrace (a background job of a non-interactive sh has SIGINT ignored; END prints the aggregations), read the output, report the net per stack."""
    out = q.mgmt('hot-dtrace-stop', 'kill -TERM $(cat /tmp/hot-dtrace.pid); sleep 8; cat /tmp/hot-dtrace.err; wc -c /tmp/hot-dtrace.out; head -c 600000 /tmp/hot-dtrace.out', 120)
    net = parse_dtrace_net(out)
    ranked = sorted(net.items(), key=lambda item: -item[1][2])
    attr = parse_dtrace_attr(out)
    if attr['WIRE'] or attr['UNWIRE']:
        q.emit(dict(kind='diagnostic', step='hot-dtrace-attr', wire_total=sum(x['count'] for x in attr['WIRE']), unwire_total=sum(x['count'] for x in attr['UNWIRE']), wire=attr['WIRE'][:40], unwire=attr['UNWIRE'][:40]))
    extra = parse_dtrace_extra(out)
    if extra:
        q.emit(dict(kind='diagnostic', step='hot-dtrace-extra', extra={k: v[:12] for k, v in extra.items()}))
    o9 = sorted(parse_dtrace_stacks(out, 'O9STK').items(), key=lambda item: -item[1])
    if o9:
        q.emit(dict(kind='diagnostic', step='hot-dtrace-o9-stacks', total=sum(v for _, v in o9), top=[dict(count=v, stack=list(st)) for st, v in o9[:10]]))
    callers = parse_dtrace_callers(out)
    q.emit(dict(kind='diagnostic', step='hot-dtrace-callers', add=callers['ADD'][:20], sub=callers['SUB'][:20]))
    q.emit(dict(kind='diagnostic', step='hot-dtrace-net', probes=chosen, stacks=len(net), net_total=sum(v[2] for v in net.values()), add_total=sum(v[0] for v in net.values()), sub_total=sum(v[1] for v in net.values()), empty_stack=net.get((), None),
                top_net=[dict(stack=list(st), add=v[0], sub=v[1], net=v[2]) for st, v in ranked[:8]], top_sub=[dict(stack=list(st), add=v[0], sub=v[1], net=v[2]) for st, v in ranked[-3:]]))


def round_command():
    if BARE == 'memfd':
        return f'{MEMFD_ROUNDS} --size {MEMFD_MIB << 20} --chunks {MEMFD_CHUNKS}'
    return f'timeout 40 {WLK} {BRIDGE_SOCKET} --hold-ms 1500 --wait-ms 20000'


def bare_rounds(q, n, log):
    """HOT_BARE=memfd|import: HOT_ROUNDS fresh processes in a row, FreeBSD wired pages and the bridge's window counters after each (2 s settle)."""
    for i in range(1, ROUNDS + 1):
        out = q.as_user(f'hot-b{n}-round-{i}', round_command() + '; echo RC=$?', 120, required=False)
        time.sleep(2.0)
        wire_probe(q, log, f'round-{i}')
        log.setdefault('round_results', []).append(out.strip().splitlines()[-2:][0][:240] if out.strip() else '')


def bare_cycle(q, n):
    """One cycle of a BISECTION mode: recorded numbers only (wire / counters after each phase), no verdicts."""
    log = dict(cycle=n, server=SERVER, bare=BARE, rows={})
    tag = f'b{n}'
    wire_probe(q, log, 'cycle-start')
    if BARE in ('memfd', 'import'):
        traced = dtrace_start(q) if DTRACE and n == 1 else None
        bare_rounds(q, n, log)
        if traced:
            dtrace_stop(q, traced)
        measured, _ = settle(q, tag, None)
        log['counters'] = counters_of(measured)
        wire_probe(q, log, 'settled')
        q.emit(dict(kind='hotplug-cycle', step=f'hot-cycle-{n}', **log))
        CYCLE_LOG.append(log)
        return measured
    traced = dtrace_start(q) if DTRACE and n == 1 else None
    if BARE == 'session':
        for part in ('a', 'b'):
            session = start_session(q, tag + part)
            wire_probe(q, log, f'session-{part}-up')
            time.sleep(LOAD_WARM_S)
            logout_session(q, tag + part, session['sid'] if session else '')
            wire_probe(q, log, f'session-{part}-logged-out')
    else:
        for sig in SIGNALS[:2]:
            kill_servers(q, tag, KILLED, sig)
            time.sleep(WINDOW_S)
            wire_probe(q, log, f'servers-down-{sig.lower()}')
            restart_servers(q, tag, KILLED)
            time.sleep(WINDOW_S)
            wire_probe(q, log, f'servers-restarted-{sig.lower()}')
    if traced:
        dtrace_stop(q, traced)
    measured, _ = settle(q, tag, None)
    log['counters'] = counters_of(measured)
    wire_probe(q, log, 'settled')
    task_census(q, tag, log['counters'].get('linux_user_tasks'))
    fbsd_dump(q, tag)
    q.emit(dict(kind='hotplug-cycle', step=f'hot-cycle-{n}', **log))
    CYCLE_LOG.append(log)
    return measured


def bare_gate(q):
    """HOT_BARE: n cycles of only a session login/logout, or only a server kill/restart (idle guest); warm-up cycle 0, then the baseline, then the series."""
    CTX.update(warmup=True)
    bare_cycle(q, 0)
    CTX.clear()
    pretouch(q)
    base, _ = settle(q, 'baseline', None)
    STATE['baseline'] = base
    fbsd_dump(q, 'baseline')
    q.emit(dict(kind='baseline', step='hot-baseline-counters', counters=counters_of(base), cycles=CYCLES, server=SERVER, session=SESSION_TYPE, bare=BARE))
    series = [counters_of(base)]
    for n in range(1, CYCLES + 1):
        series.append(counters_of(bare_cycle(q, n)))
    q.emit(dict(kind='hotplug-summary', step='hotplug-summary', bare=BARE, server=SERVER, session=SESSION_TYPE, counter_series=series,
                wire_series=[c['wire_pages'] for c in series], rounds=[[(p['phase'], p['wire']) for p in c.get('wire_phases', []) if p['phase'].startswith('round')] for c in CYCLE_LOG], tasks_series=[c['linux_user_tasks'] for c in series], mlkl_series=[c['mlkl_inuse'] for c in series], vmproj_series=[c['vmproj_live'] for c in series]))


def hotplug_gate(q):
    q.wait_ssh()
    q.grow_root()
    setup(q)
    if BARE:
        pid1 = hot(q, 'hot-pid1-baseline', 'pid1', limit=60)
        STATE.update(pid1_start=(re.search(r'start=(\d+)', pid1) or [None, ''])[1], control=('0', '0'))
        return bare_gate(q)
    pid1 = hot(q, 'hot-pid1-baseline', 'pid1', limit=60)
    ctrl = hot(q, 'hot-control-start', 'control-start', limit=60)
    one, control = re.search(r'HOT_PID1 comm=(\S+) start=(\d+)', pid1), re.search(r'HOT_CONTROL pid=(\d+) start=(\d+)', ctrl)
    if not one or not control:
        raise common.Failure('hot-baseline: PID 1 / control process not readable: ' + (pid1 + ctrl)[-300:])
    STATE.update(pid1_start=one.group(2), control=(control.group(1), control.group(2)))
    # cycle 0 is a WARM-UP (unjudged): the guest's page cache, the first-use allocations of the core and the servers' state settle; the baseline is taken after it, from a dropped page cache
    run_cycle(q, 0, None)
    CTX.clear()
    pretouch(q)
    base, _ = settle(q, 'baseline', None)
    q.check('hot-baseline', all(base[k] for k in ('status', 'bridge', 'gpu', 'snd', 'core')) and all(base[k] is not None for k in ('fds', 'wire', 'mlkl_inuse')), {k: v for k, v in base.items()})
    STATE['baseline'] = base
    task_census(q, 'baseline', counters_of(base).get('linux_user_tasks'), baseline=True)
    fbsd_dump(q, 'baseline')
    q.emit(dict(kind='baseline', step='hot-baseline-counters', counters=counters_of(base), cycles=CYCLES, server=SERVER, session=SESSION_TYPE, signals=SIGNALS, dxvk=bool(DXVK_CMD)))
    for n in range(1, CYCLES + 1):
        run_cycle(q, n, base)
    CTX.clear()
    CTX.update(cycle=None, server=SERVER)
    end_rows(q)
    summary(q)


# ---------------------------------------------------------------------------------------------------------------------------------------------------------------------------------
# selfcheck: no VM
# ---------------------------------------------------------------------------------------------------------------------------------------------------------------------------------
def asserted_rows(path):
    """Literal row names of verdict(q, 'name', ...) / q.check('name', ...) calls in the gate's functions."""
    tree = ast.parse(Path(path).read_text())
    funcs = {n.name: n for n in tree.body if isinstance(n, ast.FunctionDef)}
    names, missing = set(), [f for f in GATE_FUNCTIONS if f not in funcs]
    for fname in GATE_FUNCTIONS:
        for node in ast.walk(funcs.get(fname, ast.Module(body=[], type_ignores=[]))):
            if not isinstance(node, ast.Call):
                continue
            func = node.func
            if isinstance(func, ast.Attribute) and func.attr == 'check' and node.args and isinstance(node.args[0], ast.Constant) and isinstance(node.args[0].value, str):
                names.add(node.args[0].value)
            if isinstance(func, ast.Name) and func.id == 'verdict' and len(node.args) > 1 and isinstance(node.args[1], ast.Constant) and isinstance(node.args[1].value, str):
                names.add(node.args[1].value)
            if isinstance(func, ast.Name) and func.id == 'leak_row' and node.args and isinstance(node.args[0], ast.Constant):
                names.add(node.args[0].value)
    # the leak rows are a dict literal in leak_rows(): their keys count
    for node in ast.walk(funcs.get('leak_rows', ast.Module(body=[], type_ignores=[]))):
        if isinstance(node, ast.Dict):
            names |= {k.value for k in node.keys if isinstance(k, ast.Constant) and isinstance(k.value, str) and k.value.startswith('hot-leak-')}
    return names, missing


def guest_subcommands_used(function_names=None):
    """The first word of every subcommand literal given to hot(q, step, '...') / b9m.b9(q, step, '...') in this file."""
    tree = ast.parse(Path(__file__).read_text())
    used = dict(hot=set(), b9=set())
    for node in ast.walk(tree):
        if not isinstance(node, ast.Call):
            continue
        func = node.func
        which = 'hot' if isinstance(func, ast.Name) and func.id == 'hot' else 'b9' if isinstance(func, ast.Attribute) and func.attr == 'b9' else None
        if which is None:
            continue
        for arg in node.args[2:]:
            text = arg.value if isinstance(arg, ast.Constant) else ''.join(p.value for p in arg.values if isinstance(p, ast.Constant)) if isinstance(arg, ast.JoinedStr) else None
            if text and isinstance(text, str):
                used[which].add(text.split()[0])
    return used


def selfcheck():
    report, ok = {}, True
    # 1. planned rows == asserted rows (the union over servers; every server's plan inside it)
    found, missing_funcs = asserted_rows(Path(__file__))
    found -= {'hot-empty-screen', 'hot-outer-dmabuf', 'hot-ps5wl-built'} - set(FIXED)          # the rows of the outer compositor that was not selected
    every = set(FIXED) | set(CYCLE_ROWS) | set(LEAK_ROWS) | {ISOLATION_ROW} | {r for rows in SERVER_ROWS.values() for r in rows}
    found |= {s for s in IMPLICIT if f"q.check('{s}'" in (HERE / 'core-session.py').read_text() or f"self.check('{s}'" in (HERE / 'core-session.py').read_text()}
    per_server = {s: planned_rows(s) for s in SERVERS + ('all',)}
    report['rows'] = dict(planned=len(every), asserted=len(found), planned_not_asserted=sorted(every - found), asserted_not_planned=sorted(found - every), missing_functions=missing_funcs,
                          duplicates={s: len(r) - len(set(r)) for s, r in per_server.items() if len(r) != len(set(r))}, per_server={s: len(r) for s, r in per_server.items()})
    ok = ok and every == found and not missing_funcs and not report['rows']['duplicates'] and all(set(r) <= every for r in per_server.values())
    # 2. every guest subcommand the gate calls exists
    script = (ROOT / 'fixtures/desktop/hot-guest.sh').read_text()
    used = guest_subcommands_used()
    hot_cases = set(re.findall(r'^  ([a-z0-9-]+)\) ', script, re.M))
    b9_cases = set(re.findall(r'^  ([a-z-]+)\)', (b9m.FIXTURES / 'b9-guest.sh').read_text(), re.M))
    report['guest_subcommands'] = dict(hot_used=sorted(used['hot']), hot_unknown=sorted(used['hot'] - hot_cases), b9_used=sorted(used['b9']), b9_unknown=sorted(used['b9'] - b9_cases))
    ok = ok and not (used['hot'] - hot_cases) and not (used['b9'] - b9_cases)
    # 3. syntax: shell, C, Python; the shell commands the gate builds
    syntax = dict(hot_guest_sh=subprocess.run(['bash', '-n', str(ROOT / 'fixtures/desktop/hot-guest.sh')], capture_output=True, text=True).returncode == 0,
                  session_script=subprocess.run(['sh', '-n', '-c', WESTON_SESSION_SCRIPT], capture_output=True, text=True).returncode == 0,
                  host_command=subprocess.run(['sh', '-n', '-c', host_command('/x/lklctl')], capture_output=True, text=True).returncode == 0,
                  core_desktop_py=subprocess.run([sys.executable, '-m', 'py_compile', str(Path(__file__))], capture_output=True, text=True).returncode == 0)
    kills = {}
    for servers in [(s,) for s in SERVERS] + [SERVERS]:
        for sig in ('KILL', 'TERM'):
            kills[f'{"+".join(servers)}/{sig}'] = subprocess.run(['sh', '-n', '-c', kill_command(servers, sig)], capture_output=True, text=True).returncode == 0
    syntax['kill_commands'] = all(kills.values())
    cc = subprocess.run(['sh', '-c', 'command -v cc'], capture_output=True, text=True).stdout.strip()
    if cc:
        exe = Path(tempfile.gettempdir()) / f'wl_keymap_shm-selfcheck-{os.getpid()}'
        built = subprocess.run([cc, '-O2', '-Wall', '-Wextra', '-std=gnu11', '-o', str(exe), str(ROOT / 'fixtures/desktop/wl_keymap_shm.c')], capture_output=True, text=True)
        syntax['wl_keymap_shm_c'] = built.returncode == 0 and not built.stderr.strip()
        if built.returncode != 0 or built.stderr.strip():
            report['wl_keymap_shm_build'] = built.stderr[-600:]
        probe = subprocess.run([str(exe), '/nonexistent/socket', '--probe'], capture_output=True, text=True)
        row = json.loads(probe.stdout) if probe.stdout.startswith('{') else {}
        syntax['wl_keymap_shm_probe_fails_cleanly'] = probe.returncode == 2 and row.get('ok') is False and row.get('errno') == 'ENOENT'
        exe.unlink(missing_ok=True)
    else:
        syntax['wl_keymap_shm_c'] = 'no C compiler: not checked'
    report['syntax'] = syntax
    ok = ok and all(v is True for v in syntax.values() if v != 'no C compiler: not checked')
    # 4. the pure helpers
    status_text = ('HOT_NOW t=100.5\nHOT_PROC name=shm pid=11 alive=0 rc=135 age=2.50\nHOT_PROC name=snd pid=12 alive=1 rc= age=\nHOT_DSTATE 7:vk_compute:fence_wait 9:kworker:io \n'
                   'HOT_DESKTOP weston=33, kwin= plasmashell=\n')
    parsed = parse_status(status_text)

    def samples(*rows):
        return [dict(t=float(i), arrived=float(i), d=row) for i, row in enumerate(rows)]
    vk = ('vk_compute', 'w')
    helpers = dict(
        parse_status=parsed['procs']['shm'] == dict(pid=11, alive=False, rc='135', age=2.5) and parsed['procs']['snd']['alive'] and parsed['d'] == {7: ('vk_compute', 'fence_wait'), 9: ('kworker', 'io')}
        and parsed['desktop']['weston'] == [33] and desktop_up(parsed) == (SESSION_TYPE == 'weston'),
        stuck_in_d=stuck_in_d(samples(*[{1: vk, 2: ('kworker', 'x')}] * 6), ('vk_compute',), 5, 5.0) == {1: vk}                        # same task, same wchan, 6 samples over 5 s
        and stuck_in_d(samples(*[{1: vk}] * 5), ('vk_compute',), 5, 5.0) == {}                                                       # only 4 s
        and stuck_in_d(samples({1: vk}, {1: vk}, {}, {1: vk}, {1: vk}, {1: vk}, {1: vk}), ('vk_compute',), 5, 3.0) == {}               # broken streak
        and stuck_in_d(samples(*[{1: ('vk_compute', 'a'), 2: ('x', 'b')}] * 3 + [{1: ('vk_compute', 'c')}] * 3), ('vk_compute',), 4, 2.0) == {}   # wchan changed
        and stuck_in_d(samples(*[{1: ('lkl-umh', 'a')}] * 9), ('vk_compute',), 5, 5.0) == {},                                           # not a client of the killed group
        dtrace_extra=parse_dtrace_extra('===X shm_map_ret===\n0 12\n22 1\n===X vm_map_wire_calls===\nlkl 7\n===ATTR_WIRE===\n') == {'shm_map_ret': [('0', 12), ('22', 1)], 'vm_map_wire_calls': [('lkl', 7)]}
        and parse_dtrace_stacks('===O9STK===\n\n kernel`a+0x1\n kernel`b+0x2\n 5\n\n kernel`c+0x3\n 2\n===END===\n', 'O9STK') == {('kernel`a+0x1', 'kernel`b+0x2'): 5, ('kernel`c+0x3',): 2}
        and subprocess.run(['sh', '-n', '-c', round_command()]).returncode == 0,
        dtrace_attr=parse_dtrace_attr('===ATTR_WIRE===\nvm_page_wire|lkl|lkl worker|18446735279|1|12|9\n===ATTR_UNWIRE===\nvm_page_unwire|sh|sh|0|-1|3|2\n===END===\n')
        == {'WIRE': [dict(func='vm_page_wire', execname='lkl', thread='lkl worker', object='18446735279', otype='1', phys64mb='12', count=9)], 'UNWIRE': [dict(func='vm_page_unwire', execname='sh', thread='sh', object='0', otype='-1', phys64mb='3', count=2)]}
        and subprocess.run(['sh', '-n', '-c', 'printf %s ' + shlex.quote(dtrace_script_attr())]).returncode == 0
        and subprocess.run(['sh', '-n', '-c', wire_probe_command('/x/lklctl')]).returncode == 0,
        dtrace_net=parse_dtrace_net('===ADD===\n\n              kernel`vm_wire_add+0x1\n              kernel`vm_page_wire+0x5\n              kernel`foo+0x9\n                9\n\n              kernel`bar+0x2\n                3\n\n'
                                    '===SUB===\n\n              kernel`vm_wire_sub+0x1\n              kernel`foo+0x9\n                4\n\n===END===\n') ==
        {('kernel`vm_wire_add+0x1', 'kernel`vm_page_wire+0x5', 'kernel`foo+0x9'): (9, 0, 9), ('kernel`bar+0x2',): (3, 0, 3), ('kernel`vm_wire_sub+0x1', 'kernel`foo+0x9'): (0, 4, -4)}
        and subprocess.run(['sh', '-n', '-c', 'printf %s ' + shlex.quote(dtrace_script())]).returncode == 0,
        left_over=left_over('HOT_LEFT sway=\nHOT_LEFT pulseaudio=123,\n') == {'pulseaudio': '123,'},
        planned_all_is_union=set(planned_rows('all')) == every - {ISOLATION_ROW},
        signals=SIGNALS != ['KILL', 'KILL', 'TERM'] or [SIGNALS[(max(n, 1) - 1) % len(SIGNALS)] for n in (0, 1, 2, 3, 4)] == ['KILL', 'KILL', 'KILL', 'TERM', 'KILL'],
        load_commands=sorted(load_commands('wayland-1', 0)) == sorted(LOAD_NAMES + (('dxvk',) if DXVK_CMD else ())),
    )
    good = dict(status=dict(nkthread=100, nupcall=3), bridge=dict(window_slots=0, window_objs=0, conns_live=0, upcalls_armed=1, relays_live=0), gpu=dict(operation='gpu', ctx_live=0, blobs_live=0, blobs_mapped_live=0, fences_pending=0),
                snd=dict(streams_live=0), core=dict(mm_vmproj_live=20, mm_attached=20, proc_live=20, linux_user_tasks=47), fds=40, wire=5000, mlkl_inuse=50, mlkl_k=12, pid1_memfds=2)
    host_out = '\n'.join(json.dumps(x) for x in (dict(operation='status', nkthread=100, nupcall=3), dict(operation='bridge', **good['bridge']), dict(operation='gpu', **{k: v for k, v in good['gpu'].items() if k != 'operation'}),
                                                   dict(operation='snd', streams_live=0), dict(mm_vmproj_live=20, mm_attached=20, proc_live=20, linux_user_tasks=47))) + '\nHOT_FDS 40\nHOT_WIRE 5000\nHOT_MLKL 50 12K\n'
    parsed_m = parse_measure(host_out)
    helpers['parse_measure'] = parsed_m['fds'] == 40 and parsed_m['wire'] == 5000 and (parsed_m['mlkl_inuse'], parsed_m['mlkl_k']) == (50, 12) and parsed_m['core']['mm_vmproj_live'] == 20 and parsed_m['gpu']['ctx_live'] == 0
    clean = leak_rows(dict(good), dict(good))
    helpers['mlkl_monotonic'] = ([ok_ for ok_, _ in [leak_rows(dict(good, mlkl_inuse=52 + 9 * i, mlkl_k=12 + i), good, [(51, 12), (60, 13)][:i])['hot-leak-mlkl'] for i in (0, 2)]] == [True, False])
    helpers['leak_rows_clean'] = sorted(clean) == sorted(LEAK_ROWS) and all(ok for ok, _ in clean.values())
    breaks = dict(bridge=lambda m: m['bridge'].update(window_slots=3), gpu=lambda m: m['gpu'].update(blobs_mapped_live=1), snd=lambda m: m['snd'].update(streams_live=1), vmproj=lambda m: m['core'].update(linux_user_tasks=48),
                  wired=lambda m: m.update(wire=5065), mlkl=lambda m: m.update(mlkl_inuse=80), fds=lambda m: m.update(fds=41), kthread=lambda m: m['status'].update(nkthread=105))
    expect = dict(bridge='hot-leak-bridge', gpu='hot-leak-gpu', snd='hot-leak-snd', vmproj='hot-leak-vmproj', wired='hot-leak-wired', mlkl='hot-leak-mlkl', fds='hot-leak-kproc-fds', kthread='hot-leak-nkthread')
    for name, mutate in breaks.items():
        m = json.loads(json.dumps(good))
        mutate(m)
        failed = sorted(row for row, (ok_, _) in leak_rows(m, good).items() if not ok_)
        helpers[f'leak_break_{name}'] = failed == [expect[name]]
    report['helpers'] = helpers
    ok = ok and all(helpers.values())
    print(json.dumps(dict(kind='selfcheck', ok=ok, report=report), indent=1, sort_keys=True))
    return 0 if ok else 1


def main():
    if MODE == 'selfcheck':
        return selfcheck()
    gate_args = sys.argv[1:]
    slot = k5.slot_of(gate_args)

    def default(flag, value):
        if flag not in gate_args and not any(item.startswith(flag + '=') for item in gate_args):
            sys.argv.extend([flag, str(value)])
    default('--output', cb.ROOT / f'artifacts/core-desktop-hotplug-{SERVER}.jsonl')
    default('--ram-mib', RAM_MIB)
    default('--cmdline', k5.KERNEL_CMDLINE)
    q = DesktopGate('bridge')
    q.planned = [] if BARE else planned_rows()
    q.up_args = k5.up_args_for(slot)
    q.extra = dict(ssh_port=k5.ssh_port_for(slot), ready_timeout=int(os.environ.get('K5_READY_TIMEOUT', 600)))
    return q.execute(snd.guarded(hotplug_gate, common.Failure) if hasattr(snd, 'guarded') else hotplug_gate)


if __name__ == '__main__':
    sys.exit(main())
