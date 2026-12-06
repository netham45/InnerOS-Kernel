#!/usr/bin/env python3
"""virtio-snd gates (docs/PS5_WAYLAND_VENUS_PULSE_PLAN.md 3.12, 3.14, 5.1-5.5) on the in-kernel core, on a kvmhost slot VM.

    core-snd.py snd       BOOT with `--snd DIR pulse/native` and the FreeBSD-side fake PulseAudio server (fixtures/pa_peer.c) running; native control first (the same
                          peer driven by fixtures/pa_client.c: AUTH/NAME/CREATE/REQUEST flow/DRAIN, a bit-exact round trip, underflow, 100 streams, 60 abandoned
                          connections, a stalled peer, malformed input), then the Linux fixture fixtures/snd_probe.c through /dev/snd/pcmC0D0p: the card in
                          /proc/asound/cards, PCM info, S16_LE/48000/2 accepted and every other format/rate/channel count refused, a 2 s 997 Hz tone bit-exact
                          in the peer's recording (leading/trailing silence allowed, nothing else), the pacing numbers (wall time, REQUEST flow, no underflow),
                          xrun, DROP, 100 open/close cycles, a stalled / refusing / mute / garbling / killing server.
    core-snd.py hotplug   native lost-server control, then >= HOTPLUG_CYCLES (default 20) cycles of `kill -9` of the peer while: idle (a PCM prepared) / streaming
                          / starting (the stream is being created) / draining (the peer dies itself mid-DRAIN); SIGTERM cycles; a SIGSTOPped peer.  The guest
                          never hangs, the old stream errors, a new stream fails in bounded time while the server is down, and after every restart PREPARE
                          on the old descriptor and a fresh open both play; core alive; counters (`lklctl snd stats`) back to baseline.
    core-snd.py absent    BOOT without any server: bounded failures, no hang, no leak, then a late server works.
    core-snd.py real      (14.4 ONLY) a REAL pulseaudio 17 on FreeBSD (null sink, native protocol on the bridge directory, run as user lkldesk) and the stock Ubuntu
                          image of scripts/core-wayland-ubuntu.py: `aplay` of a 2 s 997 Hz WAV through the virtio-snd card, `parec -d lkl.monitor` on FreeBSD:
                          bit-exact PCM; pulseaudio killed and restarted under a playing stream: aplay fails or recovers, core and guest stay up, a new aplay
                          works; PipeWire's default route is recorded, not gated.
    core-snd.py real-reopen  Focused real PA MMAP reopen probe: alternate 480- and 512-frame periods above two buffer wraps; verify hw_ptr, TX and IRQ-driven progress.
    core-snd.py selfcheck no VM: every planned step name of every gate is asserted by the code and the other way round, the python tone oracle equals the C one.

Every gate keeps its assertions in the ledger (artifacts/core-snd-<gate>.jsonl or --output; the runs are filed under artifacts/wayland-bridge/snd/ like the gpu
ledgers); the summary record's `qualified` is authoritative.  Counters: `lklctl status` (kthreads, upcalls, wired bytes), `lklctl snd stats` (JSON
{"operation":"snd",...}; every field named *_live / *_pending / *_inflight, native_fds and nthreads must return to baseline, every field named *fail*/*err*/
*lost*/*refus* is expected to move when the server fails), the kproc's descriptors (procstat), and the peer's own statistics (SIGUSR1 -> JSON line in its log).
Knobs (environment): HOTPLUG_CYCLES (20), SND_REPLY_BOUND_MS (30000: how long a stream start against a mute server may take), SND_STOP_BOUND_MS (45000: a
SIGSTOPped server), SND_LEAK_FIELDS (comma list overriding the discovered leak fields), SND_REAL_CYCLES (3), SND_PA_USER (lkldesk), SND_PCM (the guest's PCM node).
The tree this runs from is synced to the VM: run it from a frozen copy.
"""
import ast
import importlib.util
import json
import math
import os
from pathlib import Path
import re
import shlex
import subprocess
import sys
import time
import shutil
import tempfile
import traceback

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'scripts/kvm-kmod'))
try:
    from k6_probes import default_key   # noqa: E402
except ImportError:                      # selfcheck needs no VM
    default_key = None

OWNER = os.environ.get('SLOT_OWNER_NAME', 'WaylandBridge')
SERVER_DIR = '/var/run/lkl-desktop'
SOCK = 'pulse/native'
SOCK_PATH = f'{SERVER_DIR}/{SOCK}'
PEER = '/tmp/pa_peer'
CLIENT = '/tmp/pa_client'
PEER_LOG = '/tmp/pa_peer.log'
PEER_PID = '/tmp/pa_peer.pid'
PEER_OUT = '/tmp/pa_peer.out'
REC_DIR = '/tmp/pa-rec'
CYCLES = int(os.environ.get('HOTPLUG_CYCLES', 20))
REPLY_BOUND_MS = int(os.environ.get('SND_REPLY_BOUND_MS', 30000))
STOP_BOUND_MS = int(os.environ.get('SND_STOP_BOUND_MS', 45000))
REAL_CYCLES = int(os.environ.get('SND_REAL_CYCLES', 3))
PA_USER = os.environ.get('SND_PA_USER', 'lkldesk')
HOT_KINDS = ('idle', 'streaming', 'starting', 'draining')
FIXTURE_SOURCES = ('fixtures/pa_peer.c', 'fixtures/pa_client.c', 'fixtures/pa_proto.h')
LEAK_RE = re.compile(r'(_live|_pending|_inflight)$|^(native_fds|nthreads)$')
FAIL_RE = re.compile(r'fail|err|lost|refus|reject|disconn|timeout', re.I)

# The tone oracle (fixtures/pa_proto.h): 2 s, 997 Hz, S16LE stereo 48 kHz, integer-only so that C and python agree to the bit.
ORACLE_SHA256 = '00e1c5f220f49e5630cdc6ba8cddcf6f940cd9cd2507637a724938dc9723d8ad'
TONE_FRAMES = 96000
_ATAN = (536870912, 316933406, 167458907, 85004756, 42667331, 21354465, 10679838, 5340245, 2670163, 1335087, 667544, 333772, 166886, 83443, 41722, 20861)
_K_Q30 = 652032874
_STEP = 89210049


def _sin_q30(phase):
    q, z, x, y = phase >> 30, phase & 0x3FFFFFFF, _K_Q30, 0
    for i in range(16):
        if z >= 0:
            x, y, z = x - (y >> i), y + (x >> i), z - _ATAN[i]
        else:
            x, y, z = x + (y >> i), y - (x >> i), z + _ATAN[i]
    return (y, x, -y, -x)[q]


def tone_frame(n):
    phase = (n * _STEP) & 0xFFFFFFFF
    return ((_sin_q30(phase) * 16383 + (1 << 29)) >> 30, (_sin_q30((phase + 0x40000000) & 0xFFFFFFFF) * 16383 + (1 << 29)) >> 30)


def tone_bytes(first=0, frames=TONE_FRAMES):
    import struct
    return b''.join(struct.pack('<hh', *tone_frame(first + n)) for n in range(frames))


def wav_bytes(pcm):
    import struct
    return (b'RIFF' + struct.pack('<I', 36 + len(pcm)) + b'WAVEfmt ' + struct.pack('<IHHIIHH', 16, 1, 2, 48000, 192000, 4, 16) + b'data' + struct.pack('<I', len(pcm)) + pcm)


def check_tone_bytes(data, expect_frames=TONE_FRAMES):
    """Python twin of pa_tone_check(): leading and trailing all-zero frames are skipped, the rest must be exactly the oracle."""
    frames = len(data) // 4
    lead = 0
    while lead < frames and data[4 * lead:4 * lead + 4] == b'\0\0\0\0':
        lead += 1
    end = frames
    while end > lead and data[4 * (end - 1):4 * end] == b'\0\0\0\0':
        end -= 1
    ok = len(data) % 4 == 0 and end - lead == expect_frames and data[4 * lead:4 * end] == tone_bytes(0, expect_frames)
    return dict(ok=ok, lead_frames=lead, trail_frames=frames - end, tone_frames=end - lead)


# The steps each gate asserts.  `selfcheck` (and the planned list of the summary record) compare them with the literal names used by q.check() in the gate functions.
PLAN = {
    'snd': dict(funcs=('control_phase', 'snd_gate', 'scripted_peer'), steps=[
        'peer-up', 'control-handshake', 'control-selftest', 'control-bit-exact', 'control-flow', 'control-underflow', 'control-many', 'control-conns', 'control-stall',
        'control-bad-input', 'control-refused', 'control-no-reply', 'control-events', 'control-peer-clean',
        'snd-cards', 'snd-info', 'snd-params', 'snd-tone', 'snd-tone-bit-exact', 'snd-tone-pacing', 'snd-tone-flow', 'snd-tone-no-underflow', 'snd-tone-again', 'snd-mmap-timed', 'snd-mmap-timed-bit-exact', 'snd-mmap-timed-paced', 'snd-mmap-timed-no-underflow',
        'snd-peer-no-violations', 'snd-xrun', 'snd-drop', 'snd-loop-100', 'snd-loop-counters', 'snd-stats-schema', 'snd-core-counters',
        'snd-stall-completes', 'snd-stall-bit-exact', 'snd-stall-long-bounded', 'snd-stall-long-core-alive', 'snd-stall-long-counters', 'snd-after-stall-works',
        'snd-underflow-handled', 'snd-after-underflow-works', 'snd-killed-handled', 'snd-after-killed-works',
        'snd-garbage-handled', 'snd-after-garbage-works', 'snd-refused-bounded', 'snd-after-refused-works', 'snd-no-reply-bounded', 'snd-after-no-reply-works',
        'snd-final-bit-exact', 'snd-final-peer-clean',
        'end-snd-baseline', 'end-kthreads-baseline', 'end-upcalls-baseline', 'end-wired-unchanged', 'end-kproc-fds', 'end-core-alive']),
    'hotplug': dict(funcs=('hot_cycle', 'hotplug_gate'), steps=[
        'peer-up', 'hot-control-idle', 'hot-control-stream', 'hot-control-start', 'hot-control-drain',
        'hot-ready', 'hot-probe-ok', 'hot-loss-noticed', 'hot-recovered-same-fd', 'hot-recovered-new-fd', 'hot-core-alive', 'hot-peer-dead', 'hot-counters',
        'hot-cycles', 'hot-idle', 'hot-streaming', 'hot-starting', 'hot-draining', 'hot-term-cycles', 'hot-stopped-peer', 'hot-stopped-recovers',
        'end-snd-baseline', 'end-kthreads-baseline', 'end-upcalls-baseline', 'end-wired-unchanged', 'end-kproc-fds', 'end-core-alive']),
    'absent': dict(funcs=('absent_gate',), steps=[
        'absent-cards-recorded', 'absent-tryplay-bounded', 'absent-counted', 'absent-late-peer-works', 'absent-late-peer-bit-exact', 'absent-no-leak',
        'end-kthreads-baseline', 'end-upcalls-baseline', 'end-wired-unchanged', 'end-kproc-fds', 'end-core-alive']),
    'real': dict(funcs=('real_gate', 'real_play', 'real_hotplug', 'real_mmap_timed'), steps=[
        'real-control-pulseaudio-up', 'real-control-selftest', 'real-control-bit-exact', 'real-card-present', 'real-aplay-lists-card', 'real-aplay-ok', 'real-bit-exact', 'real-mmap-timed', 'real-mmap-timed-bit-exact',
        'real-copy-path', 'real-pulseaudio-killed', 'real-guest-alive-down', 'real-core-alive-down', 'real-pulseaudio-restarted', 'real-aplay-after-restart',
        'real-bit-exact-after-restart', 'real-pipewire-recorded', 'real-counters', 'end-core-alive']),
    'real-reopen': dict(funcs=('real_reopen_gate',), steps=[
        'real-mmap-reopen', 'real-mmap-reopen-tx', 'real-mmap-drop-restart', 'real-mmap-xrun-restart',
        'real-mmap-xrun-retained-stream', 'end-core-alive']),
}


def parse_rows(text, fixture):
    rows = []
    for line in text.splitlines():
        line = line.strip()
        if line.startswith('{') and line.endswith('}'):
            try:
                row = json.loads(line)
            except ValueError:
                continue
            if row.get('fixture') == fixture:
                rows.append(row)
    return rows


def json_lines(text):
    out = []
    for line in text.splitlines():
        line = line.strip()
        if line.startswith('{') and line.endswith('}'):
            try:
                out.append(json.loads(line))
            except ValueError:
                continue
    return out


def _load_common():
    spec = importlib.util.spec_from_file_location('core_k2', Path(__file__).with_name('core-k2.py'))
    module = importlib.util.module_from_spec(spec)
    sys.modules[spec.name] = module
    spec.loader.exec_module(module)
    # Only this gate's fixtures (the shared builder takes its lists from these module globals for an unknown stage name).
    module.ASM_FIXTURES = ()
    module.C_FIXTURES = ('kmod_init', 'snd_probe')
    return module


def leak_fields(base):
    forced = os.environ.get('SND_LEAK_FIELDS')
    if forced:
        return tuple(f for f in forced.split(',') if f)
    return tuple(k for k, v in base.items() if LEAK_RE.search(k) and isinstance(v, (int, float)))


def fail_fields(base):
    return tuple(k for k, v in base.items() if FAIL_RE.search(k) and isinstance(v, (int, float)) and not LEAK_RE.search(k))


def make_snd_class(common):
    """The Qualification of the fixture gates (snd, hotplug, absent); built lazily so that `selfcheck` needs no harness."""

    class Snd(common.Qualification):
        boot_peer = True

        # ---- plumbing --------------------------------------------------------------------------------------------------------------------------------

        def setup(self):
            os.environ['K2_BOOT_EXTRA'] = (os.environ.get('K2_BOOT_EXTRA', '') + f' --snd {SERVER_DIR} {SOCK}').strip()
            self.consumed = set()
            super().setup()

        def control(self, step, *arguments, required=True):
            if step == 'boot':
                self.prepare_native()
            return super().control(step, *arguments, required=required)

        def prepare_native(self):
            """Before BOOT: the server directory (the core opens it at BOOT: it must not be replaced afterwards), the peer and the control client built in the VM from
            the same sources and, unless the gate boots without a server, the peer itself."""
            self.run('snd-server-dir', f'kill -9 $(cat {PEER_PID}) 2>/dev/null; rm -rf {SERVER_DIR} && mkdir -p {SERVER_DIR}/pulse && chmod 755 {SERVER_DIR} {SERVER_DIR}/pulse', required=False)
            self.invoke('sync-snd-fixtures', 'sync', *FIXTURE_SOURCES)
            build = self.run('build-snd-native', f'cd {common.GUEST}/fixtures && cc -O2 -Wall -Wextra -o {PEER} pa_peer.c && cc -O2 -Wall -Wextra -o {CLIENT} pa_client.c', 180)
            self.emit(dict(kind='diagnostic', step='native-build-warnings', stderr=build.get('stderr', '')[-3000:], stdout=build.get('stdout', '')[-3000:]))
            if self.boot_peer:
                self.start_peer('peer-boot')

        def mgmt(self, step, remote, timeout=60):
            """A command in its own management ssh session (background servers: `run` waits for every descendant of its script)."""
            key = default_key()
            command = ['ssh', '-i', str(key), '-o', 'BatchMode=yes', '-o', 'IdentitiesOnly=yes', '-o', 'StrictHostKeyChecking=no', '-o', 'UserKnownHostsFile=/dev/null',
                       '-o', 'ConnectTimeout=15', '-o', f'ProxyCommand=ssh -o BatchMode=yes {shlex.quote(self.args.host)} -W %h:%p', '-p', str(2300 + self.args.slot * 10),
                       'root@127.0.0.1', '/bin/sh -c ' + shlex.quote(remote)]
            started = time.monotonic()
            result = subprocess.run(command, capture_output=True, text=True, timeout=timeout)
            self.emit(dict(kind='command', step=step, command=['mgmt', remote], exit_status=result.returncode, timed_out=False,
                           stdout=result.stdout, stderr=result.stderr[-2000:], elapsed_seconds=time.monotonic() - started))
            if result.returncode != 0:
                raise common.Failure(step + ': ' + (result.stdout + result.stderr)[-1500:])
            return result.stdout

        def start_peer(self, step, *extra):
            """(Re)start the peer; its previous log is kept as PEER_LOG.old.  Returns its pid."""
            self.mgmt(step, f'kill -9 $(cat {PEER_PID}) 2>/dev/null; sleep 0.2; mv -f {PEER_LOG} {PEER_LOG}.old 2>/dev/null; rm -f {SOCK_PATH}; rm -rf {REC_DIR}; mkdir -p {REC_DIR}; '
                            f'nohup {PEER} --listen {SOCK_PATH} --log {PEER_LOG} --record {REC_DIR} {" ".join(extra)} </dev/null >{PEER_OUT} 2>&1 & echo $! > {PEER_PID}; '
                            f'i=0; while [ ! -S {SOCK_PATH} ] && [ $i -lt 50 ]; do sleep 0.1; i=$((i+1)); done; sleep 0.2; test -S {SOCK_PATH}')
            return int(self.mgmt(step + '-pid', f'cat {PEER_PID}').strip())

        def kill_peer(self, step, sig='KILL'):
            self.run(step, f'kill -{sig} $(cat {PEER_PID}) 2>/dev/null; sleep 0.3; true', required=False)

        def peer_alive(self, step):
            return self.run(step, f'kill -0 $(cat {PEER_PID}) 2>/dev/null', required=False).get('exit_status') == 0

        def peer_events(self, step, ev, limit=4000):
            out = self.run(step, f"grep {shlex.quote(chr(34) + 'ev' + chr(34) + ':' + chr(34) + ev + chr(34))} {PEER_LOG} | tail -n {limit}; true", required=False)
            return json_lines(out.get('stdout', ''))

        def peer_stats(self, step):
            """SIGUSR1: the peer appends a `stats` line to its log."""
            self.run(step + '-signal', f'kill -USR1 $(cat {PEER_PID}); sleep 0.4', required=False)
            rows = self.peer_events(step, 'stats', 20)
            self.check(step + '-schema', bool(rows), rows, blocked=True)
            return rows[-1]

        def check_tone_file(self, step, path, frames=TONE_FRAMES):
            out = self.run(step, f'{PEER} --check-tone {shlex.quote(path)} --frames {frames}', required=False)
            rows = parse_rows(out.get('stdout', ''), 'pa_peer')
            return rows[-1] if rows else dict(ok=False, raw=out)

        def peer_stats_until(self, step, pred, timeout=20):
            """peer_stats until `pred(stats)` holds (the guest's RELEASE drains in the background: the server's streams end a moment later) or the timeout."""
            deadline = time.monotonic() + timeout
            while True:
                st = self.peer_stats(step)
                if pred(st) or time.monotonic() >= deadline:
                    return st
                time.sleep(1.0)

        def last_recording(self, step, since=None, frames=TONE_FRAMES):
            """The peer's last finished stream (waiting for the guest's RELEASE to drain and the stream to end): its statistics and the verdict of the tone checker on its recording."""
            st = self.peer_stats_until(step + '-stats', lambda s: s.get('streams_live') == 0 and (since is None or s.get('streams_created', 0) > since.get('streams_created', 0)), 30)
            if not st.get('last_file'):
                return st, dict(ok=False, error='no recording')
            return st, self.check_tone_file(step + '-check', st['last_file'], frames)

        def status(self, step):
            rows = self.control(step, 'status')
            row = next((r for r in rows if r.get('operation') == 'status'), None)
            self.check(step + '-schema', row is not None, rows, blocked=True)
            return row

        def snd(self, step):
            rows = self.control(step, 'snd', 'stats')
            row = next((r for r in rows if r.get('operation') == 'snd'), None)
            if row is not None and isinstance(row.get('stats'), dict):          # tolerate a nested stats object: the counters are what the gates read
                row = {**row, **row['stats']}
            self.check(step + '-schema', row is not None, rows, blocked=True)
            return row

        def snd_settled(self, step, base, fields, timeout=20):
            """`lklctl snd stats` until every leak field is back at `base` (teardown is asynchronous), or the timeout; returns the last sample."""
            deadline = time.monotonic() + timeout
            while True:
                g = self.snd(step)
                if all(g.get(f) == base.get(f) for f in fields) or time.monotonic() >= deadline:
                    return g
                time.sleep(0.5)

        def core_alive(self, step):
            rows = self.control(step, 'state')
            return any(r.get('operation') == 'state' and r.get('state') == 2 for r in rows)

        def kproc_fds(self, step):
            out = self.run(step, "p=$(ps -axo pid,comm | awk '$2==\"lkl\"{print $1; exit}'); procstat -f $p | wc -l").get('stdout', '').strip()
            self.check(step + '-count', out.isdigit() and int(out) > 0, out)
            return int(out)

        def probe(self, step, *args):
            """Run snd_probe in the guest to completion; its JSON row (the row of THIS mode: a controller `go` may print while a `hot` probe ends)."""
            pid = self.spawn(step, self.fixture_dir_linux + '/snd_probe-linux', *args, console=True)
            self.wait(step, pid, expected_status=None)
            return self.collect(step, 1, pred=lambda r: r.get('mode') == args[0] and r.get('event') != 'ready')[0]

        def probe_spawn(self, step, *args):
            return self.spawn(step, self.fixture_dir_linux + '/snd_probe-linux', *args, console=True)

        def collect(self, step, expected=1, timeout=60, pred=None, fixture='snd_probe', soft=False):
            """The next `expected` not yet consumed rows of `fixture` that satisfy `pred` (rows are consumed by position in the console log)."""
            deadline = time.monotonic() + timeout
            while True:
                text = self.logs(step + '-out')
                fresh = [(i, r) for i, r in enumerate(parse_rows(text, fixture)) if (fixture, i) not in self.consumed and (pred is None or pred(r))]
                if len(fresh) >= expected:
                    for i, _ in fresh[:expected]:
                        self.consumed.add((fixture, i))
                    return [r for _, r in fresh[:expected]]
                if time.monotonic() >= deadline:
                    if soft:
                        return []
                    self.check(step + '-output', False, dict(have=len(fresh), want=expected, tail=text[-1500:]))
                time.sleep(0.3)

        def native(self, step, *args, limit=180):
            """pa_client against the peer, natively in the VM; its JSON row (ok false and the raw result when it printed none)."""
            out = self.run(step, f'{CLIENT} {SOCK_PATH} {shlex.join(map(str, args))}', limit, required=False)
            rows = parse_rows(out.get('stdout', ''), 'pa_client')
            return rows[-1] if rows else dict(ok=False, raw=out)

    return Snd


# ---- shared phases -------------------------------------------------------------------------------------------------------------------------------------

def control_phase(q):
    """The control: the same peer, driven natively by the tiny pa_client (the protocol the core's client speaks, no Linux, no ALSA)."""
    q.check('peer-up', q.run('peer-socket', f'test -S {SOCK_PATH}', required=False).get('exit_status') == 0)
    r = q.native('control-handshake-run', 'handshake')
    q.check('control-handshake', r.get('ok') is True and r.get('server_version') == 35, r)
    r = q.native('control-selftest-run', 'selftest')
    q.check('control-selftest', r.get('ok') is True and r.get('ev_underflow') == 0 and r.get('bytes_sent') == 384000, r)
    st, chk_row = q.last_recording('control-rec')
    q.emit(dict(kind='control', step='native-selftest', result=r, peer=st, tone_check=chk_row))
    q.check('control-bit-exact', chk_row.get('ok') is True and st.get('last_sha256') == ORACLE_SHA256 and st.get('violations') == 0, dict(stats=st, check=chk_row))
    r = q.native('control-flow-run', 'play', 1, '--tlength-ms', 100, '--minreq-ms', 20)
    q.check('control-flow', r.get('ok') is True and r.get('ev_requests', 0) >= 15 and r.get('ev_underflow') == 0 and 900 <= r.get('play_total_ms', 0) <= 2500 and
            r.get('tlength') == 19200 and r.get('minreq') == 3840, r)
    r = q.native('control-underflow-run', 'underflow')
    q.check('control-underflow', r.get('ok') is True and r.get('ev_underflow') == 1 and r.get('underflow_offset') == r.get('bytes_written'), r)
    r = q.native('control-many-run', 'many', 100)
    q.check('control-many', r.get('ok') is True and r.get('streams') == 100 and r.get('failed_streams') == 0, r)
    r = q.native('control-conns-run', 'conns', 60)
    q.check('control-conns', r.get('ok') is True, r)
    time.sleep(1.0)
    st = q.peer_stats('control-leak-stats')
    q.emit(dict(kind='control', step='native-leaks', peer=st))
    q.start_peer('control-peer-stall', '--pace', 'stall:1500')
    r = q.native('control-stall-run', 'stall')
    q.check('control-stall', r.get('ok') is True and r.get('eagains', 0) > 0, r)
    q.start_peer('control-peer-bad')
    bad = [q.native(f'control-bad-{k}-run', 'bad', k) for k in ('frame', 'shm', 'packet', 'cmd', 'server-cmd', 'misaligned', 'unknown-channel')]
    q.check('control-bad-input', all(r.get('ok') is True for r in bad), bad)
    q.start_peer('control-peer-refuse', '--refuse-auth')
    r = q.native('control-refused-run', 'refused')
    q.check('control-refused', r.get('ok') is True, r)
    q.start_peer('control-peer-mute', '--no-reply', 'auth')
    r = q.native('control-no-reply-run', 'noreply', 1500)
    q.check('control-no-reply', r.get('ok') is True, r)
    evs = []
    for flag, extra, key in (('--underflow-at', '48000,150', 'ev_underflow'), ('--suspend-at', '48000,100', 'ev_suspended_true'), ('--move-at', '48000', 'ev_moved')):
        q.start_peer('control-peer-events', flag, extra)
        r = q.native('control-events-run', 'events', 1)
        evs.append((key, r.get('ok') is True and r.get(key) == 1))
    q.check('control-events', all(ok for _, ok in evs), evs)
    q.start_peer('control-peer-restore')
    q.check('control-peer-clean', q.peer_alive('control-peer-alive'))


# ---- gate: snd ------------------------------------------------------------------------------------------------------------------------------------------

def tone_and_check(q, step, *args, frames=TONE_FRAMES):
    """A tone through the guest's PCM and the verdict on what the peer recorded; returns (probe row, peer stats before, peer stats after, checker row)."""
    before = q.peer_stats(step + '-before')
    row = q.probe(step, 'tone', *args)
    q.snd(step + '-after-snd')         # the device's counters (and, in a trace build, its trace words) right after the probe
    st, chk_row = q.last_recording(step + '-rec', since=before, frames=frames)
    return row, before, st, chk_row


def scripted_peer(q, step, flags, probe_args, bound_s=120):
    """A peer with a script flag and one tone attempt through the guest: the probe's row and the peer's statistics.  The probe may fail (that is the point); it must end."""
    q.start_peer(step + '-peer', *flags)
    t0 = time.monotonic()
    pid = q.probe_spawn(step, *probe_args)
    q.wait(step + '-wait', pid, expected_status=None)
    elapsed = time.monotonic() - t0
    row = q.collect(step, 1, pred=lambda r: r.get('mode') == probe_args[0] and r.get('event') != 'ready')[0]
    return row, q.peer_stats_until(step + '-stats', lambda s: s.get('streams_live') == 0, 25), elapsed


def snd_gate(q):
    base = q.status('baseline')
    base_fds = q.kproc_fds('baseline-fds')
    sb = q.snd('baseline-snd')
    fields = leak_fields(sb)
    q.emit(dict(kind='baseline', status=base, snd=sb, kproc_fds=base_fds, leak_fields=fields, fail_fields=fail_fields(sb)))
    q.check('snd-stats-schema', sb.get('operation') == 'snd' and bool(fields), dict(row=sb, leak_fields=fields))
    control_phase(q)

    # --- the card, the PCM, the parameter space ---
    r = q.probe('cards', 'cards')
    q.check('snd-cards', r.get('ok') is True, r)
    r = q.probe('info', 'info')
    q.check('snd-info', r.get('ok') is True, r)
    r = q.probe('params', 'params')
    q.check('snd-params', r.get('ok') is True and r.get('refused') == r.get('cases'), r)

    # --- the tone: bit-exact through the peer's recording, paced like real time, no underflow, flow control seen ---
    cbefore = q.snd('before-tone-snd')
    row, before, st, chk_row = tone_and_check(q, 'tone')
    q.check('snd-tone', row.get('ok') is True and row.get('xruns') == 0 and row.get('frames_written') == TONE_FRAMES, row)
    q.check('snd-tone-bit-exact', chk_row.get('ok') is True and chk_row.get('tone_frames') == TONE_FRAMES, dict(check=chk_row, sha256=st.get('last_sha256'), exact_sha=st.get('last_sha256') == ORACLE_SHA256))
    q.emit(dict(kind='pacing', step='tone', probe=row, peer_before=before, peer_after=st, tone_check=chk_row))
    # A tx buffer completes when the sound has PLAYED (the device's playback model, within one period), so ALSA's ring is the only slack: aplay fills the whole buffer at once, the last period
    # is due about one period before the tone has played out, and the DRAIN returns then: the tone takes its length minus about a period (and the probe's own start-up) and must not take much longer.
    buffer_s = row.get('buffer_frames', 0) / 48000.0
    period_s = row.get('period_frames', 0) / 48000.0
    lo, hi = max(0.3, 2.0 - 2 * period_s - 0.4), 2.0 + 3.0
    q.check('snd-tone-pacing', lo <= row.get('wall_ms', 0) / 1000.0 <= hi, dict(lo_s=lo, hi_s=hi, wall_ms=row.get('wall_ms'), write_ms=row.get('write_ms'), drain_ms=row.get('drain_ms'),
                                                                                   buffer_frames=row.get('buffer_frames')))
    requests = st.get('requests_sent', 0) - before.get('requests_sent', 0)
    q.check('snd-tone-flow', requests >= 5 and st.get('request_bytes_total', 0) - before.get('request_bytes_total', 0) >= 384000 and
            st.get('max_queue', 0) <= 2 * 4 * row.get('buffer_frames', 0) and st.get('max_outstanding', 0) <= 4194304, dict(requests=requests, before=before, after=st))
    q.check('snd-tone-no-underflow', st.get('underflows') == before.get('underflows') and st.get('overflows') == before.get('overflows'), dict(before=before, after=st))
    # the core's own counters agree with the peer: every PCM byte the device wrote to the server arrived, no buffer failed, nothing malformed
    cafter = q.snd('after-tone-snd')
    q.check('snd-core-counters', cafter.get('pa_bytes_out', 0) - cbefore.get('pa_bytes_out', 0) == st.get('bytes_total', 0) - before.get('bytes_total', 0) >= 384000 and
            cafter.get('tx_io_err') == cbefore.get('tx_io_err') and cafter.get('pa_underflows') == cbefore.get('pa_underflows') and cafter.get('malformed') == 0 and
            cafter.get('pa_streams_created', 0) - cbefore.get('pa_streams_created', 0) == st.get('streams_created', 0) - before.get('streams_created', 0) == 1 and
            cafter.get('pa_connects', 0) - cbefore.get('pa_connects', 0) == st.get('conns_total', 0) - before.get('conns_total', 0) == 1 and
            cafter.get('starts', 0) - cbefore.get('starts', 0) == 1, dict(before=cbefore, after=cafter, peer_before=before, peer_after=st))
    row2, before2, st2, chk2 = tone_and_check(q, 'tone-again', '1', '--period-frames', '480', '--buffer-frames', '1920', frames=48000)      # another stream, small buffers
    q.check('snd-tone-again', row2.get('ok') is True and chk2.get('ok') is True and chk2.get('tone_frames') == 48000, dict(probe=row2, check=chk2))
    q.check('snd-peer-no-violations', st2.get('violations') == 0 and st2.get('misaligned') == 0 and st2.get('unknown_channel') == 0 and st2.get('unsupported') == 0, st2)

    # --- a PipeWire-shaped writer (MMAP, 8 periods prefilled, one period per period of wall time, 512/8192): hw_ptr must follow PLAYBACK, never burst up to appl_ptr (XRUN) ---
    mbefore = q.peer_stats('mmap-timed-before')
    mrow = q.probe('mmap-timed', 'mmap-timed')
    q.snd('mmap-timed-after-snd')
    mst, mchk = q.last_recording('mmap-timed-rec', since=mbefore, frames=TONE_FRAMES)
    q.emit(dict(kind='diagnostic', step='mmap-timed-peer-log', output=q.mgmt('mmap-timed-peer-log-read', f'tail -c 5000 {PEER_LOG}')[-5000:]))     # the peer's events around the stream end (drain / drain_ack / request / underflow timing)
    q.check('snd-mmap-timed', mrow.get('ok') is True and mrow.get('xruns') == 0 and mrow.get('frames_written') == TONE_FRAMES and mrow.get('period_frames') == 512 and
            mrow.get('buffer_frames') == 8192, mrow)
    q.check('snd-mmap-timed-bit-exact', mchk.get('ok') is True and mchk.get('tone_frames') == TONE_FRAMES, dict(check=mchk, sha256=mst.get('last_sha256'), exact_sha=mst.get('last_sha256') == ORACLE_SHA256))
    # the writes are timed (one period per 10.67 ms): 96000 frames minus the 8 prefilled periods take ~1.9 s, never a burst
    q.check('snd-mmap-timed-paced', 1.7 <= mrow.get('write_ms', 0) / 1000.0 <= 6.0 and mrow.get('min_avail_frames', 0) >= 0, dict(write_ms=mrow.get('write_ms'), min_avail=mrow.get('min_avail_frames'), row=mrow))
    q.check('snd-mmap-timed-no-underflow', mst.get('underflows') == mbefore.get('underflows') and mst.get('violations') == 0, dict(before=mbefore, after=mst))
    q.emit(dict(kind='pacing', step='mmap-timed', probe=mrow, peer_before=mbefore, peer_after=mst, tone_check=mchk))

    # --- xrun, DROP, setup/teardown loops ---
    r = q.probe('xrun', 'xrun')
    q.check('snd-xrun', r.get('ok') is True, r)
    r = q.probe('drop', 'drop')
    q.check('snd-drop', r.get('ok') is True, r)
    before = q.peer_stats('peer-before-loop')
    c_before_loop = q.snd('before-loop-snd')
    r = q.probe('loop', 'loop', 100)
    q.check('snd-loop-100', r.get('ok') is True and r.get('failed_cycles') == 0, r)
    after = q.peer_stats_until('peer-after-loop', lambda s: s.get('streams_live') == 0)
    g = q.snd_settled('after-loop', sb, fields)
    created = after.get('streams_created', 0) - before.get('streams_created', 0)
    connected = after.get('conns_total', 0) - before.get('conns_total', 0)
    q.check('snd-loop-counters', 1 <= created <= 2 * r.get('cycles', 0) and
            g.get('pa_streams_created', 0) - c_before_loop.get('pa_streams_created', 0) == created and
            g.get('pa_connects', 0) - c_before_loop.get('pa_connects', 0) == connected == created and
            g.get('starts', 0) - c_before_loop.get('starts', 0) >= created and
            after.get('streams_live') == 0 and all(g.get(f) == sb.get(f) for f in fields),
            dict(peer_before=before, peer_after=after, core_before=c_before_loop, base=sb, now=g))

    # --- scripted servers: each one tone attempt that must end, and a normal tone afterwards ---
    # a stall the driver survives: ALSA waits buffer*1.1 for hw_ptr progress, so a short stall (well below that for any buffer the device accepts) must finish bit-exact
    row, st, elapsed = scripted_peer(q, 'stall', ('--pace', 'stall:80'), ('tone', '2'))
    chk_row = q.check_tone_file('stall-check', st['last_file']) if st.get('last_file') else dict(ok=False)
    q.check('snd-stall-completes', row.get('ok') is True and elapsed < 60, dict(row=row, elapsed=elapsed))
    q.check('snd-stall-bit-exact', chk_row.get('ok') is True, dict(check=chk_row, stats=st))
    # a stall longer than that makes the stock driver give up (EIO, inherent to ALSA): it must END within a bound, the core stays up, the counters return, a normal tone follows
    row, st, elapsed = scripted_peer(q, 'stall-long', ('--pace', 'stall:2500'), ('tone', '2'))
    q.emit(dict(kind='diagnostic', step='stall-long-outcome', row=row, peer=st))
    q.check('snd-stall-long-bounded', elapsed < 60 and row.get('mode') == 'tone', dict(row=row, elapsed=elapsed, peer=st))
    q.check('snd-stall-long-core-alive', q.core_alive('stall-long-core-state'))
    g = q.snd_settled('after-stall-long', sb, fields)
    q.check('snd-stall-long-counters', all(g.get(f) == sb.get(f) for f in fields), dict(base=sb, now=g, fields=fields))
    q.start_peer('peer-plain-0')
    row, _, st, chk_row = tone_and_check(q, 'after-stall-long')
    q.check('snd-after-stall-works', row.get('ok') is True and chk_row.get('ok') is True, dict(row=row, check=chk_row))
    row, st, elapsed = scripted_peer(q, 'underflow', ('--underflow-at', '96000,300'), ('tone', '2'))
    q.emit(dict(kind='diagnostic', step='underflow-outcome', row=row, peer=st))
    q.check('snd-underflow-handled', elapsed < 90 and st.get('underflows', 0) >= 1, dict(row=row, elapsed=elapsed, peer=st))
    q.start_peer('peer-plain-1')
    row, _, st, chk_row = tone_and_check(q, 'after-underflow')
    q.check('snd-after-underflow-works', row.get('ok') is True and chk_row.get('ok') is True, dict(row=row, check=chk_row))
    row, st, elapsed = scripted_peer(q, 'killed', ('--killed-at', '96000'), ('tone', '2'))
    q.emit(dict(kind='diagnostic', step='killed-outcome', row=row, peer=st))
    q.check('snd-killed-handled', elapsed < 90 and st.get('streams_live') == 0, dict(row=row, elapsed=elapsed, peer=st))
    q.start_peer('peer-plain-2')
    row, _, st, chk_row = tone_and_check(q, 'after-killed')
    q.check('snd-after-killed-works', row.get('ok') is True and chk_row.get('ok') is True, dict(row=row, check=chk_row))
    row, st, elapsed = scripted_peer(q, 'garbage', ('--garbage-after', '40000,frame'), ('tone', '2'))
    q.emit(dict(kind='diagnostic', step='garbage-outcome', row=row, peer=st))
    q.check('snd-garbage-handled', elapsed < 90 and st.get('garbage_sent') == 1, dict(row=row, elapsed=elapsed, peer=st))
    q.start_peer('peer-plain-3')
    row, _, st, chk_row = tone_and_check(q, 'after-garbage')
    q.check('snd-after-garbage-works', row.get('ok') is True and chk_row.get('ok') is True, dict(row=row, check=chk_row))
    fb = q.snd('before-refused')
    row, st, elapsed = scripted_peer(q, 'refused', ('--refuse-auth',), ('tryplay', REPLY_BOUND_MS))
    fa = q.snd('after-refused')
    q.emit(dict(kind='diagnostic', step='refused-outcome', row=row, peer=st, snd_before=fb, snd_after=fa))
    q.check('snd-refused-bounded', row.get('ok') is True and not row.get('all_ok') and elapsed * 1000 < REPLY_BOUND_MS + 15000, dict(row=row, elapsed=elapsed, peer=st))
    q.start_peer('peer-plain-4')
    row, _, st, chk_row = tone_and_check(q, 'after-refused')
    q.check('snd-after-refused-works', row.get('ok') is True and chk_row.get('ok') is True, dict(row=row, check=chk_row))
    row, st, elapsed = scripted_peer(q, 'mute', ('--no-reply', 'auth'), ('tryplay', REPLY_BOUND_MS))
    q.emit(dict(kind='diagnostic', step='mute-outcome', row=row, peer=st))
    q.check('snd-no-reply-bounded', row.get('ok') is True and elapsed * 1000 < REPLY_BOUND_MS + 15000, dict(row=row, elapsed=elapsed, peer=st))
    q.start_peer('peer-plain-5')
    row, _, st, chk_row = tone_and_check(q, 'after-mute')
    q.check('snd-after-no-reply-works', row.get('ok') is True and chk_row.get('ok') is True, dict(row=row, check=chk_row))

    # --- the last word: a tone through the plain peer is still bit-exact and the peer saw nothing it dislikes ---
    q.start_peer('peer-final')
    row, _, st, chk_row = tone_and_check(q, 'final')
    q.check('snd-final-bit-exact', row.get('ok') is True and chk_row.get('ok') is True, dict(row=row, check=chk_row))
    q.check('snd-final-peer-clean', st.get('violations') == 0 and st.get('misaligned') == 0 and st.get('streams_live') == 0, st)

    # --- leaks ---
    q.kill_peer('final-peer-stop', 'TERM')
    time.sleep(3.0)
    end = q.status('end-state')
    ends = q.snd_settled('end-snd', sb, fields)
    q.check('end-snd-baseline', all(ends.get(f) == sb.get(f) for f in fields), dict(base=sb, end=ends, fields=fields))
    q.check('end-kthreads-baseline', end['nkthread'] <= base['nkthread'] + 2, dict(base=base, end=end))
    q.check('end-upcalls-baseline', end['nupcall'] == base['nupcall'], dict(base=base, end=end))
    q.check('end-wired-unchanged', end['mem_wired_bytes'] == base['mem_wired_bytes'], dict(base=base, end=end))
    q.check('end-kproc-fds', q.kproc_fds('end-fds') <= base_fds, dict(base=base_fds))
    q.check('end-core-alive', q.core_alive('end-core-state'))


# ---- gate: hotplug --------------------------------------------------------------------------------------------------------------------------------------

def hot_cycle(q, index, kind, sig, base, fields):
    """One cycle: the peer dies (signal `sig`, or by itself for every other `starting` cycle) while the probe's PCM is in the situation `kind`."""
    own_death = kind == 'starting' and (index // len(HOT_KINDS)) % 2 == 1
    extra = {'starting': ('--die-at', 'create') if own_death else ()}.get(kind, ())
    q.start_peer(f'hot-peer-{index}', *extra)
    reopen = (index // 8) % 2 == 1               # the PCM has one substream: a new stream while the server is down needs the old descriptor closed (cycles 8-15 do that)
    pid = q.probe_spawn(f'hot-probe-{index}', 'hot', kind, *(('reopen',) if reopen else ()))
    ready = q.collect(f'hot-ready-{index}', 1, 60, pred=lambda r: r.get('event') == 'ready')[0]
    q.check('hot-ready', ready.get('event') == 'ready' and ready.get('kind') == kind, ready)
    if kind == 'draining':                       # the probe's DRAIN is in flight when `ready` arrives: the controller kills the server a moment later (the played-byte count the peer
        time.sleep(0.1)                          # sees depends on the device's write-ahead and the driver's buffer: a self-kill threshold is not portable)
        q.kill_peer(f'hot-kill-{index}', sig)
    elif not own_death:
        q.kill_peer(f'hot-kill-{index}', sig)
    time.sleep(0.6)
    q.probe(f'hot-go-{index}', 'go')             # the server is down (or dies at the probe's first start): the probe records what the old stream and a new one do
    q.collect(f'hot-down-{index}', 1, 240, pred=lambda r: r.get('event') == 'down_done')     # ... and says when it is done: only then does the server come back
    q.check('hot-peer-dead', not q.peer_alive(f'hot-peer-dead-{index}'), dict(kind=kind, cycle=index, own_death=own_death))
    q.kill_peer(f'hot-ensure-dead-{index}', 'KILL')
    q.start_peer(f'hot-peer-restart-{index}')
    q.probe(f'hot-go2-{index}', 'go2')
    deadline = time.monotonic() + 150
    row = None
    while row is None:
        got = q.collect(f'hot-result-{index}', 1, 10, pred=lambda r: r.get('mode') == 'hot' and 'event' not in r, soft=True)
        if got:
            row = got[0]
        elif time.monotonic() > deadline:
            q.any_timeout = True
            q.check('hot-probe-ok', False, dict(kind=kind, cycle=index, error='no result row: the probe did not exit (guest hang)'))
    q.wait(f'hot-reap-{index}', pid, expected_status=None)
    q.check('hot-probe-ok', row.get('ok') is True, dict(kind=kind, cycle=index, row=row))
    if kind in ('streaming', 'draining'):
        q.check('hot-loss-noticed', bool(row.get('first_error_errno')) or bool(row.get('drain_errno')) or bool(row.get('down_start_errno')) or bool(row.get('down_prepare_errno')),
                dict(kind=kind, cycle=index, row=row))
    else:
        q.check('hot-loss-noticed', True, dict(kind=kind, cycle=index, note='nothing to notice for this kind'))
    q.check('hot-recovered-same-fd', row.get('recover_same_fd_ok') == 1, row)
    q.check('hot-recovered-new-fd', row.get('recover_new_fd_ok') == 1, row)
    q.check('hot-core-alive', q.core_alive(f'hot-core-{index}'))
    g = q.snd_settled(f'hot-settle-{index}', base, fields)
    q.check('hot-counters', all(g.get(f) == base.get(f) for f in fields), dict(cycle=index, kind=kind, base=base, now=g))
    return row


def hotplug_gate(q):
    base = q.status('baseline')
    base_fds = q.kproc_fds('baseline-fds')
    sb = q.snd('baseline-snd')
    fields = leak_fields(sb)
    q.emit(dict(kind='baseline', status=base, snd=sb, kproc_fds=base_fds, leak_fields=fields))
    q.check('peer-up', q.run('peer-socket', f'test -S {SOCK_PATH}', required=False).get('exit_status') == 0)
    # native control: the same four situations without Linux
    for kind in ('idle', 'stream', 'start', 'drain'):
        pid = q.start_peer(f'control-peer-{kind}')
        r = q.native(f'control-lost-{kind}-run', 'lost', kind, pid)
        q.check('hot-control-' + kind, r.get('ok') is True, r)
    q.start_peer('control-restore')
    # the cycles
    done = dict.fromkeys(HOT_KINDS, 0)
    for i in range(CYCLES):
        kind = HOT_KINDS[i % len(HOT_KINDS)]
        hot_cycle(q, i, kind, 'KILL', sb, fields)
        done[kind] += 1
    q.check('hot-cycles', sum(done.values()) >= 20 and sum(done.values()) == CYCLES, done)
    for kind in HOT_KINDS:
        q.check('hot-' + kind, done[kind] >= 1 if CYCLES < 20 else done[kind] >= 5, done)
    # graceful end of the server (SIGTERM closes its connections and unlinks the socket): idle, streaming, starting
    terms = 0
    for i, kind in enumerate(HOT_KINDS):
        if kind in ('idle', 'streaming', 'starting'):
            hot_cycle(q, 1000 + i * len(HOT_KINDS), kind, 'TERM', sb, fields)       # (index // 4) % 2 == 0 for starting: the controller sends the signal
            terms += 1
    q.check('hot-term-cycles', terms == 3, terms)
    # a peer that never answers: SIGSTOP; a start against it ends in bounded time, then everything recovers
    pid = q.start_peer('stop-peer')
    q.run('stop-peer-stop', f'kill -STOP {pid}', required=False)
    r = q.probe('stopped-tryplay', 'tryplay', STOP_BOUND_MS)
    q.check('hot-stopped-peer', r.get('ok') is True, r)
    q.run('stop-peer-cont', f'kill -CONT {pid}', required=False)
    q.kill_peer('stop-peer-kill', 'KILL')
    q.start_peer('stop-peer-restart')
    row = q.probe('stopped-recover', 'tone', '1')
    st, chk_row = q.last_recording('stopped-recover-rec', frames=48000)
    q.check('hot-stopped-recovers', row.get('ok') is True and chk_row.get('ok') is True, dict(row=row, check=chk_row))
    q.kill_peer('final-peer-stop', 'TERM')
    time.sleep(3.0)
    end = q.status('end-state')
    ends = q.snd_settled('end-snd', sb, fields)
    q.check('end-snd-baseline', all(ends.get(f) == sb.get(f) for f in fields), dict(base=sb, end=ends, fields=fields))
    q.check('end-kthreads-baseline', end['nkthread'] <= base['nkthread'] + 2, dict(base=base, end=end))
    q.check('end-upcalls-baseline', end['nupcall'] == base['nupcall'], dict(base=base, end=end))
    q.check('end-wired-unchanged', end['mem_wired_bytes'] == base['mem_wired_bytes'], dict(base=base, end=end))
    q.check('end-kproc-fds', q.kproc_fds('end-fds') <= base_fds, dict(base=base_fds))
    q.check('end-core-alive', q.core_alive('end-core-state'))


# ---- gate: absent ---------------------------------------------------------------------------------------------------------------------------------------

def absent_gate(q):
    base = q.status('baseline')
    base_fds = q.kproc_fds('baseline-fds')
    sb = q.snd('baseline-snd')
    fields = leak_fields(sb)
    ffields = fail_fields(sb)
    r = q.probe('absent-cards', 'cards')
    q.emit(dict(kind='diagnostic', step='absent-cards', row=r))
    q.check('absent-cards-recorded', bool(r), r)           # whether the card exists without a server is the device's design: recorded, not gated
    r = q.probe('absent-tryplay', 'tryplay', REPLY_BOUND_MS)
    q.check('absent-tryplay-bounded', r.get('ok') is True, r)           # ok = every step ended within the bound; all_ok is whatever the device decided
    g = q.snd('after-absent')
    moved = {f: (sb.get(f), g.get(f)) for f in ffields if g.get(f) != sb.get(f)}
    q.check('absent-counted', bool(r.get('all_ok')) or bool(moved), dict(row=r, moved=moved, fail_fields=ffields, base=sb, now=g))
    q.start_peer('late-peer')
    row = q.probe('late-peer-tone', 'tone', '1')
    st, chk_row = q.last_recording('late-peer-rec', frames=48000)
    q.check('absent-late-peer-works', row.get('ok') is True, row)
    q.check('absent-late-peer-bit-exact', chk_row.get('ok') is True and chk_row.get('tone_frames') == 48000, dict(check=chk_row, stats=st))
    q.kill_peer('late-peer-stop', 'TERM')
    time.sleep(2.0)
    g = q.snd_settled('absent-settle', sb, fields)
    q.check('absent-no-leak', all(g.get(f) == sb.get(f) for f in fields if f != 'native_fds') and g.get('native_fds', 0) <= sb.get('native_fds', 0) + 1, dict(base=sb, now=g))
    end = q.status('end-state')
    q.check('end-kthreads-baseline', end['nkthread'] <= base['nkthread'] + 2, dict(base=base, end=end))
    q.check('end-upcalls-baseline', end['nupcall'] == base['nupcall'], dict(base=base, end=end))
    q.check('end-wired-unchanged', end['mem_wired_bytes'] == base['mem_wired_bytes'], dict(base=base, end=end))
    q.check('end-kproc-fds', q.kproc_fds('end-fds') <= base_fds + 1, dict(base=base_fds))
    q.check('end-core-alive', q.core_alive('end-core-state'))


# ---- gate: real (14.4 only) -----------------------------------------------------------------------------------------------------------------------------

PA_CONF = ('load-module module-null-sink sink_name=lkl norewinds=1 rate=48000 channels=2\n'
           f'load-module module-native-protocol-unix socket={SOCK_PATH} auth-anonymous=1\n')
PA_DAEMON_CONF = 'enable-shm = no\nenable-memfd = no\nexit-idle-time = -1\nflat-volumes = no\n'
PA_HOME = '/tmp/lkl-pa-home'
PA_ENV = f'HOME={PA_HOME} PULSE_RUNTIME_PATH={SERVER_DIR}/pulse-run PULSE_STATE_PATH={PA_HOME}/state XDG_RUNTIME_DIR={SERVER_DIR}/pulse-run'
PULSE_SERVER_URL = f'unix:{SOCK_PATH}'


def pa_start_command():
    return (f'pkill -9 -x pulseaudio; rm -f {SOCK_PATH}; '
            f'nohup su -m {PA_USER} -c "env {PA_ENV} pulseaudio -n --daemonize=no --exit-idle-time=-1 -F /tmp/lkl.pa --disable-shm=yes --log-target=file:/tmp/lkl-pa.log -vvv" '
            f'</dev/null >/tmp/lkl-pa.out 2>&1 & echo $! > /tmp/lkl-pa.pid; '
            f'for i in 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16 17 18 19 20; do test -S {SOCK_PATH} && chmod 777 {SOCK_PATH} && exit 0; sleep 0.5; done; cat /tmp/lkl-pa.log | tail -30; exit 1')


def pa_capture_start(name, seconds_hint=0):
    return (f'rm -f /tmp/{name}.raw; nohup su -m {PA_USER} -c "env {PA_ENV} PULSE_SERVER={PULSE_SERVER_URL} parec -d lkl.monitor --raw --rate=48000 --channels=2 --format=s16le" '
            f'</dev/null >/tmp/{name}.raw 2>/tmp/{name}.err & echo $! > /tmp/{name}.pid; sleep 1.0; kill -0 $(cat /tmp/{name}.pid)')


def pa_capture_stop(name):
    return f'sleep 1.0; pkill -TERM -x parec; sleep 0.5; ls -l /tmp/{name}.raw; sha256 -q /tmp/{name}.raw'


def make_real_class():
    """The stock-Ubuntu Qualification (scripts/core-wayland-ubuntu.py's UbuntuWayland, extended the way core-venus-ubuntu.py extends it): loaded only for this gate."""
    here = Path(__file__).resolve().parent
    spec = importlib.util.spec_from_file_location('core_wayland_ubuntu_for_snd', here / 'core-wayland-ubuntu.py')
    wu = importlib.util.module_from_spec(spec)
    sys.modules[spec.name] = wu
    spec.loader.exec_module(wu)
    cb, k5, common = wu.cb, wu.k5, wu.common

    class SndUbuntu(wu.UbuntuWayland):
        keep_server_dir = True      # the pulse socket lives there and was created before BOOT: the core opened the directory at BOOT

        def control(self, step, *arguments, required=True):
            if step == 'boot':
                self.invoke('sync-snd-fixtures', 'sync', *FIXTURE_SOURCES)
                self.run('build-snd-native', f'cd {common.GUEST}/fixtures && cc -O2 -Wall -Wextra -o {PEER} pa_peer.c && cc -O2 -Wall -Wextra -o {CLIENT} pa_client.c', 180, setup_transport=True)
                self.run('snd-server-dir-pre', f'rm -rf {SERVER_DIR} && mkdir -p {SERVER_DIR}/pulse {SERVER_DIR}/pulse-run && chmod 755 {SERVER_DIR}', setup_transport=True)
                self.run('install-pulseaudio', 'env ASSUME_ALWAYS_YES=yes pkg install -y pulseaudio', 900, setup_transport=True)
                self.run('pa-user', f'id {PA_USER} >/dev/null 2>&1 || pw useradd -n {PA_USER} -m -s /bin/sh; mkdir -p {PA_HOME}/.config/pulse {PA_HOME}/state; '
                         f'chown -R {PA_USER} {SERVER_DIR}/pulse {SERVER_DIR}/pulse-run {PA_HOME}; chmod 755 {SERVER_DIR}/pulse {SERVER_DIR}/pulse-run', setup_transport=True)
                self.run('pa-config', f"printf %s {shlex.quote(PA_CONF)} > /tmp/lkl.pa; printf %s {shlex.quote(PA_DAEMON_CONF)} > {PA_HOME}/.config/pulse/daemon.conf; "
                         f'chown {PA_USER} {PA_HOME}/.config/pulse/daemon.conf; chmod 644 /tmp/lkl.pa', setup_transport=True)
                self.mgmt('pulseaudio-start', pa_start_command(), 120)
                arguments = arguments + ('--snd', SERVER_DIR, SOCK)
            return super().control(step, *arguments, required=required)

        def pcm_native(self, step, *args, limit=180):
            out = self.run(step, f'{CLIENT} {SOCK_PATH} {shlex.join(map(str, args))}', limit, required=False)
            rows = parse_rows(out.get('stdout', ''), 'pa_client')
            return rows[-1] if rows else dict(ok=False, raw=out)

        def check_tone_file(self, step, path, frames=TONE_FRAMES):
            out = self.run(step, f'{PEER} --check-tone {shlex.quote(path)} --frames {frames}', required=False)
            rows = parse_rows(out.get('stdout', ''), 'pa_peer')
            return rows[-1] if rows else dict(ok=False, raw=out)

        def snd(self, step):
            rows = self.control(step, 'snd', 'stats')
            row = next((r for r in rows if r.get('operation') == 'snd'), {})
            return {**row, **row['stats']} if isinstance(row.get('stats'), dict) else row

        def core_alive(self, step):
            rows = self.control(step, 'state')
            return any(r.get('operation') == 'state' and r.get('state') == 2 for r in rows)

        def gscp_to(self, step, local, remote):
            key = Path(k5.ssh_key())
            command = ['scp', '-J', self.args.host, '-P', str(self.extra['ssh_port']), '-i', str(key), '-o', 'BatchMode=yes', '-o', 'IdentitiesOnly=yes',
                       '-o', 'StrictHostKeyChecking=no', '-o', 'UserKnownHostsFile=/dev/null', '-o', 'ConnectTimeout=20', str(local), f'{wu.GUEST_USER}@127.0.0.1:{remote}']
            started = time.monotonic()
            result = subprocess.run(command, capture_output=True, text=True, timeout=300)
            self.emit(dict(kind='command', step=step, command=['scp', str(local), remote], exit_status=result.returncode, timed_out=False, stdout=result.stdout[-2000:],
                           stderr=result.stderr[-2000:], elapsed_seconds=time.monotonic() - started))
            if result.returncode != 0:
                raise common.Failure(f'{step}: scp failed: {result.stderr[-800:]}')

    return SndUbuntu, wu, cb, k5, common


def real_play(q, tag, wav_remote='/tmp/tone.wav', device='hw:CARD=SoundCard,DEV=0'):
    """aplay the WAV through the virtio-snd card while the FreeBSD side records the null sink's monitor; returns (aplay rc text, capture check row)."""
    q.mgmt(f'capture-start-{tag}', pa_capture_start(f'cap-{tag}'))
    out = q.gssh(f'aplay-{tag}', f'aplay -D {device} {wav_remote} 2>&1; echo RC=$?', 120, required=False)
    q.mgmt(f'capture-stop-{tag}', pa_capture_stop(f'cap-{tag}'))
    return out, q.check_tone_file(f'capture-check-{tag}', f'/tmp/cap-{tag}.raw')


def real_hotplug(q, base_snd, fields):
    """pulseaudio dies under a playing stream (and comes back), REAL_CYCLES times."""
    long_wav = '/tmp/tone30.wav'
    for n in range(1, REAL_CYCLES + 1):
        q.gssh(f'hot{n}-aplay-start', f'nohup sh -c "aplay -D hw:CARD=SoundCard,DEV=0 {long_wav} > /tmp/aplay-hot.log 2>&1; echo RC=\\$? >> /tmp/aplay-hot.log" </dev/null >/dev/null 2>&1 & echo started', 30)
        time.sleep(4.0)
        out = q.mgmt(f'hot{n}-pa-kill', 'pkill -9 -x pulseaudio; sleep 1; pgrep -l pulseaudio; true')
        q.check('real-pulseaudio-killed', 'pulseaudio' not in out, out)
        out = q.gssh(f'hot{n}-guest-alive-down', 'sleep 6; uname -r; cat /tmp/aplay-hot.log | tail -5; pgrep -l aplay || true', 90)
        q.emit(dict(kind='diagnostic', step=f'hot{n}-aplay-while-down', output=out[-800:]))
        q.check('real-guest-alive-down', re.match(r'\d+\.\d+', out.strip().splitlines()[0] if out.strip() else '') is not None, out)
        q.check('real-core-alive-down', q.core_alive(f'hot{n}-core-down'))
        q.gssh(f'hot{n}-aplay-stop', 'pkill -TERM aplay; sleep 1; pkill -KILL aplay; true', 30, required=False)
        q.mgmt(f'hot{n}-pa-restart', pa_start_command(), 120)
        q.check('real-pulseaudio-restarted', q.run(f'hot{n}-pa-socket', f'test -S {SOCK_PATH}', required=False).get('exit_status') == 0)
        out, row = real_play(q, f'hot{n}')
        q.check('real-aplay-after-restart', 'RC=0' in out, out[-600:])
        q.check('real-bit-exact-after-restart', row.get('ok') is True, row)
        g = q.snd(f'hot{n}-snd')
        q.emit(dict(kind='diagnostic', step=f'hot{n}-snd-stats', snd=g, base=base_snd))


def stage_mmap_probe(q):
    """Build the static MMAP probe (no guest alsa-lib or package changes)."""
    work = Path(tempfile.mkdtemp(prefix='core-snd-probe-'))
    try:
        exe = work / 'snd_probe'
        built = subprocess.run(['cc', '-O2', '-static', '-Wall', '-o', str(exe), str(ROOT / 'fixtures/snd_probe.c')], capture_output=True, text=True)
        if built.returncode != 0:
            return built.stderr[-600:]
        q.gscp_to('scp-snd-probe', exe, '/tmp/snd_probe')
    finally:
        shutil.rmtree(work, ignore_errors=True)
    return None


def real_mmap_timed(q):
    """Record the PipeWire-shaped MMAP writer against the FreeBSD null sink."""
    error = stage_mmap_probe(q)
    if error is not None:
        return dict(ok=False, error=error), dict(ok=False)
    q.mgmt('capture-start-mmap-timed', pa_capture_start('cap-mmap-timed'))
    out = q.gssh('mmap-timed', 'chmod +x /tmp/snd_probe && /tmp/snd_probe mmap-timed; echo RC=$?', 120, required=False)
    q.mgmt('capture-stop-mmap-timed', pa_capture_stop('cap-mmap-timed'))
    rows = parse_rows(out, 'snd_probe')
    row = q.check_tone_file('capture-check-mmap-timed', '/tmp/cap-mmap-timed.raw', TONE_FRAMES)
    return (rows[-1] if rows else dict(ok=False, raw=out[-800:])), row


def real_gate(q):
    q.wait_ssh()
    base = q.status('baseline')
    base_snd = q.snd('baseline-snd')
    fields = leak_fields(base_snd)
    # --- the control on the FreeBSD side: the same client the fake peer is tested with, against the real server, and the real monitor capture ---
    q.check('real-control-pulseaudio-up', q.run('pa-socket', f'test -S {SOCK_PATH}', required=False).get('exit_status') == 0)
    q.mgmt('control-capture-start', pa_capture_start('cap-control'))
    r = q.pcm_native('control-selftest-run', 'selftest', '--tlength-ms', 100, '--minreq-ms', 20)
    q.mgmt('control-capture-stop', pa_capture_stop('cap-control'))
    q.check('real-control-selftest', r.get('ok') is True and r.get('ev_underflow', 0) <= 1, r)      # the NATIVE control against real PulseAudio: one scheduling underflow under the other slot's load is not the device's
    row = q.check_tone_file('control-capture-check', '/tmp/cap-control.raw')
    q.check('real-control-bit-exact', row.get('ok') is True, row)
    q.emit(dict(kind='control', step='native-real-pulseaudio', result=r, tone_check=row))
    # --- the card, alsa-utils ---
    out = q.gssh('proc-asound', 'cat /proc/asound/cards; cat /proc/asound/pcm; ls -l /dev/snd', 60, required=False)
    q.check('real-card-present', 'virtio-snd' in out and 'playback' in out.lower(), out[-800:])
    q.gssh('apt-update', 'sudo -n apt-get -o APT::Update::Error-Mode=any update', 600)
    q.gssh('install-alsa-utils', 'sudo -n env DEBIAN_FRONTEND=noninteractive apt-get install -y alsa-utils && command -v aplay', 1500)
    guest_user = os.environ.get('LKL_SSH_USER', 'ubuntu')
    q.gssh('audio-group', f'sudo -n usermod -aG audio {guest_user}; id {guest_user}; ls -l /dev/snd', 60)      # the PCM node is root:audio 0660 (a desktop session gets it through logind ACLs)
    out = q.gssh('aplay-l', 'aplay -l; aplay -L | grep -A1 -i "^hw:CARD=SoundCard"', 60, required=False)
    q.check('real-aplay-lists-card', 'SoundCard' in out and 'hw:CARD=SoundCard,DEV=0' in out, out[-800:])
    # --- the WAV: the oracle, generated here (python, integer-only: identical to the C oracle), copied into the guest ---
    work = Path(tempfile.mkdtemp(prefix='core-snd-real-'))
    try:
        pcm = tone_bytes()
        assert __import__('hashlib').sha256(pcm).hexdigest() == ORACLE_SHA256
        (work / 'tone.wav').write_bytes(wav_bytes(pcm))
        (work / 'tone30.wav').write_bytes(wav_bytes(pcm * 15))
        q.gscp_to('scp-tone', work / 'tone.wav', '/tmp/tone.wav')
        q.gscp_to('scp-tone30', work / 'tone30.wav', '/tmp/tone30.wav')
    finally:
        shutil.rmtree(work, ignore_errors=True)
    out, row = real_play(q, 'main')
    q.check('real-aplay-ok', 'RC=0' in out, out[-600:])
    q.check('real-bit-exact', row.get('ok') is True and row.get('tone_frames') == TONE_FRAMES, dict(check=row, aplay=out[-400:]))
    out, row = real_mmap_timed(q)
    q.check('real-mmap-timed', out.get('ok') is True and out.get('xruns') == 0 and out.get('frames_written') == TONE_FRAMES, out)
    q.check('real-mmap-timed-bit-exact', row.get('ok') is True and row.get('tone_frames') == TONE_FRAMES, row)
    pa_log = q.run('pa-log', 'grep -ci "native-protocol-unix\\|Negotiated SHM" /tmp/lkl-pa.log; grep -i "Negotiated SHM" /tmp/lkl-pa.log | tail -3; grep -ic "underrun" /tmp/lkl-pa.log; true', required=False)
    q.emit(dict(kind='diagnostic', step='pulseaudio-log', stdout=pa_log.get('stdout', '')))
    stat = q.pcm_native('pa-stat-handshake', 'handshake')
    q.check('real-copy-path', 'Negotiated SHM: no' in pa_log.get('stdout', ''), pa_log.get('stdout', ''))
    q.emit(dict(kind='diagnostic', step='real-handshake', row=stat))
    # --- default route of the desktop stack: recorded, not gated (card 0 is snd-aloop's Loopback: the default device is not the virtio-snd card) ---
    out = q.gssh('pipewire-state', 'command -v wpctl pw-cli pactl pw-play pipewire pipewire-pulse 2>&1; (wpctl status 2>&1 || true) | head -30; (pactl info 2>&1 || true) | head -12; '
                 'systemctl --user is-active pipewire wireplumber 2>&1 | head -4; aplay -L 2>&1 | grep -A1 -i "SoundCard" | head -12; echo done', 120, required=False)
    q.check('real-pipewire-recorded', bool(out), out[-1200:])
    q.emit(dict(kind='diagnostic', step='pipewire-default-route', output=out[-3000:]))
    real_hotplug(q, base_snd, fields)
    deadline = time.monotonic() + 30
    while True:                                  # the lingering streams of the killed aplays end asynchronously
        end = q.snd('end-snd')
        if all(end.get(f) == base_snd.get(f) for f in fields) or time.monotonic() > deadline:
            break
        time.sleep(1.0)
    q.check('real-counters', all(end.get(f) == base_snd.get(f) for f in fields), dict(base=base_snd, end=end, fields=fields))
    q.check('end-core-alive', q.core_alive('end-core-state'))


def real_reopen_gate(q):
    q.wait_ssh()
    error = stage_mmap_probe(q)
    if error is not None:
        raise RuntimeError('snd_probe build failed: ' + error)
    begin = q.snd('reopen-snd-before')
    out = q.gssh('reopen-mmap', 'chmod +x /tmp/snd_probe; for i in 1 2 3 4; do '
                 'sudo -n timeout 4s /tmp/snd_probe mmap-timed --period-frames 480 --buffer-frames 7680 --chunk-frames 512 --frames 38400 || exit; '
                 'sudo -n timeout 4s /tmp/snd_probe mmap-timed --period-frames 512 --buffer-frames 8192 --frames 40960 || exit; '
                 'done', 40, required=False)
    rows = parse_rows(out, 'snd_probe')
    q.check('real-mmap-reopen', len(rows) == 8 and all(r.get('ok') is True and r.get('xruns') == 0 and
             r.get('period_frames') == (512 if i % 2 else 480) and
             r.get('buffer_frames') == 16 * r['period_frames'] and
             r.get('periods_played_before_drain', 0) > 32 for i, r in enumerate(rows)), rows or out)
    end = q.snd('reopen-snd-after')
    q.check('real-mmap-reopen-tx', end.get('tx_ok', 0) - begin.get('tx_ok', 0) == 8 * 80 and
            end.get('tx_io_err') == begin.get('tx_io_err') and end.get('ctl_errors') == begin.get('ctl_errors'),
            dict(before=begin, after=end))
    restart = 'sudo -n timeout 6s /tmp/snd_probe mmap-timed --period-frames 480 --buffer-frames 7680 --chunk-frames 512 --frames 38400 --restart-count 3'
    for mode in ('xrun', 'drop'):
        before = q.snd(f'{mode}-restart-snd-before')
        out = q.gssh(f'{mode}-restart-mmap', f'for i in 1 2 3 4; do {restart} --restart-{mode} || exit; done', 36, required=False)
        rows = parse_rows(out, 'snd_probe')
        after = q.snd(f'{mode}-restart-snd-after')
        settle_until = time.monotonic() + 5
        while after.get('streams_live') != before.get('streams_live') and time.monotonic() < settle_until:
            time.sleep(0.25)
            after = q.snd(f'{mode}-restart-snd-settling')
        passed = (
                len(rows) == 4 and all(r.get('ok') is True and r.get('restart_count') == 3 and
                r.get('restart_pending_frames', 0) >= 480 and
                r.get('restart_partial_frames') == 256 and r.get('restart_periods') == 8 and
                r.get('periods_played_before_drain', 0) > 32 for r in rows) and
                after.get('starts', 0) - before.get('starts', 0) == 16 and
                after.get('prepares', 0) - before.get('prepares', 0) == 16 and
                after.get('set_params', 0) - before.get('set_params', 0) == 4 and
                after.get('ctl_errors') == before.get('ctl_errors') and
                after.get('tx_ok', 0) - before.get('tx_ok', 0) >= 4 * 80 and
                after.get('tx_buffers', 0) - before.get('tx_buffers', 0) >= 4 * (80 + 8 * 3))
        evidence = dict(rows=rows, before=before, after=after)
        if not passed:
            ctl = shlex.quote(q.ctl_path)
            q.run(f'{mode}-restart-core-log', f"{ctl} logs | grep -E 'snd: (ctl|tx-vq)' | tail -80", required=False)
        if mode == 'xrun':
            q.check('real-mmap-xrun-restart', passed, evidence)
            q.check('real-mmap-xrun-retained-stream',
                    4 <= after.get('pa_streams_created', 0) - before.get('pa_streams_created', 0) <= 16 and
                    isinstance(before.get('streams_live'), int) and
                    after.get('streams_live') == before.get('streams_live'), evidence)
        else:
            q.check('real-mmap-drop-restart', passed, evidence)
    q.check('end-core-alive', q.core_alive('end-core-state'))


# ---- driver ---------------------------------------------------------------------------------------------------------------------------------------------

def guarded(gate_fn, failure):
    """The harness's execute() records only a few exception types as failures and reports `qualified` whatever else happened: turn every other exception, and a gate that returned
    without attempting all of its planned steps, into a recorded failure."""
    def run(q):
        try:
            gate_fn(q)
        except failure:
            raise
        except Exception as error:            # noqa: BLE001 - anything unexpected is a failed gate, with its traceback in the ledger
            raise failure('gate-exception: ' + ''.join(traceback.format_exception_only(type(error), error)).strip() + ' | ' + traceback.format_exc()[-1500:])
        missing = [step for step in q.planned if step not in q.attempted]
        if missing:
            raise failure('planned steps not executed: ' + ', '.join(missing))
    return run


GATES = {'snd': snd_gate, 'hotplug': hotplug_gate, 'absent': absent_gate, 'real': real_gate, 'real-reopen': real_reopen_gate}


def planned_steps():
    """Names of the literal q.check('...') calls of the gate functions, per gate."""
    tree = ast.parse(Path(__file__).read_text())
    funcs = {n.name: n for n in tree.body if isinstance(n, ast.FunctionDef)}
    found = {}
    for gate, plan in PLAN.items():
        names = set()
        for fname in plan['funcs']:
            if fname not in funcs:
                continue
            for node in ast.walk(funcs[fname]):
                if isinstance(node, ast.Call) and isinstance(node.func, ast.Attribute) and node.func.attr == 'check' and node.args:
                    arg = node.args[0]
                    if isinstance(arg, ast.Constant) and isinstance(arg.value, str):
                        names.add(arg.value)
                    elif isinstance(arg, ast.BinOp) and isinstance(arg.left, ast.Constant):          # `'hot-' + kind` style names: checked through PLAN only
                        if arg.left.value == 'hot-control-':
                            names.update('hot-control-' + k for k in ('idle', 'stream', 'start', 'drain'))
                        if arg.left.value == 'hot-':
                            names.update('hot-' + k for k in HOT_KINDS)
        found[gate] = names
    return found


def selfcheck():
    found = planned_steps()
    report = {}
    ok = True
    for gate, plan in PLAN.items():
        planned, seen = set(plan['steps']), found[gate]
        report[gate] = dict(planned=len(planned), asserted=len(seen), planned_not_asserted=sorted(planned - seen), asserted_not_planned=sorted(seen - planned),
                            duplicates=len(plan['steps']) - len(planned))
        ok = ok and planned == seen and len(plan['steps']) == len(planned)
    # the python tone oracle: table, digest, and (when a C compiler is around) the C oracle of pa_proto.h
    import hashlib
    table_ok = _ATAN == tuple(round(math.atan(2.0 ** -i) / (2 * math.pi) * 2 ** 32) for i in range(16))
    constants_ok = _STEP == (997 << 32) // 48000 and _K_Q30 == round(math.prod(1 / math.sqrt(1 + 2.0 ** (-2 * i)) for i in range(16)) * 2 ** 30)
    pcm = tone_bytes()
    digest = hashlib.sha256(pcm).hexdigest()
    first, last = tone_frame(0), tone_frame(TONE_FRAMES - 1)
    deviation = max(abs(a - round(16383 * math.sin(2 * math.pi * ((n * _STEP) & 0xFFFFFFFF) / 2 ** 32))) for n, (a, _) in ((n, tone_frame(n)) for n in range(0, TONE_FRAMES, 97)))
    oracle = dict(table_ok=table_ok, constants_ok=constants_ok, sha256=digest, sha256_ok=digest == ORACLE_SHA256, first_frame=first, last_frame=last,
                  edges_nonzero=first != (0, 0) and last != (0, 0), max_deviation_from_libm_sine=deviation, checker_ok=check_tone_bytes(b'\0' * 400 + pcm + b'\0' * 1200)['ok'] and
                  not check_tone_bytes(pcm[:-4])['ok'] and not check_tone_bytes(pcm[:1000] + b'\1' + pcm[1001:])['ok'])
    ok = ok and all(v for k, v in oracle.items() if k.endswith('_ok') or k == 'edges_nonzero') and deviation <= 2
    cc = subprocess.run(['sh', '-c', 'command -v cc'], capture_output=True, text=True).stdout.strip()
    if cc:
        exe = Path('/tmp') / f'pa_peer-selfcheck-{os.getpid()}'
        built = subprocess.run([cc, '-O2', '-Wall', '-Wextra', '-o', str(exe), str(ROOT / 'fixtures/pa_peer.c')], capture_output=True, text=True)
        if built.returncode == 0:
            c_digest = subprocess.run([str(exe), '--tone-sha256'], capture_output=True, text=True).stdout.strip()
            oracle['c_sha256_equal'] = c_digest == digest
            ok = ok and c_digest == digest
        else:
            oracle['c_build_error'] = built.stderr[-400:]
            ok = False
        exe.unlink(missing_ok=True)
    else:
        oracle['c_sha256_equal'] = 'no C compiler: not checked'
    print(json.dumps(dict(kind='selfcheck', ok=ok, gates=report, oracle=oracle), indent=1, sort_keys=True))
    return 0 if ok else 1


def guard(argv):
    """Destructive slot operations (up/reset/run) only on a slot this agent owns."""
    slot = 1
    for n, a in enumerate(argv):
        if a == '--slot' and n + 1 < len(argv):
            slot = int(argv[n + 1])
        elif a.startswith('--slot='):
            slot = int(a.split('=', 1)[1])
    record = Path(os.environ.get('SLOT_OWNER_RECORD', ROOT / 'artifacts/slot-owners.json'))
    result = subprocess.run([sys.executable, str(ROOT / 'scripts/slot_owner_guard.py'), str(slot), OWNER, '--record', str(record)], capture_output=True, text=True)
    if result.returncode != 0:
        sys.exit(f'slot guard refused: {result.stdout}{result.stderr}'.strip())


def main():
    if len(sys.argv) < 2 or sys.argv[1] not in tuple(GATES) + ('selfcheck',):
        sys.exit('usage: core-snd.py {snd|hotplug|absent|real|real-reopen|selfcheck} [harness options: --slot N --tier 11|11.0|14 --blob ... --output ...]')
    gate = sys.argv.pop(1)
    if gate == 'selfcheck':
        return selfcheck()
    guard(sys.argv[1:])
    options = sys.argv[1:]
    tier = '14'
    for n, a in enumerate(options):
        if a == '--tier' and n + 1 < len(options):
            tier = options[n + 1]
        elif a.startswith('--tier='):
            tier = a.split('=', 1)[1]
    if gate in ('real', 'real-reopen'):
        if tier != '14':
            sys.exit('the real gate runs on tier 14 only (pkg pulseaudio 17 and the stock Ubuntu image are 14.4 inputs)')
        return main_real(options, gate)
    common = _load_common()
    Snd = make_snd_class(common)
    if '--output' not in options:
        sys.argv.extend(['--output', str(ROOT / f'artifacts/core-snd-{gate}.jsonl')])
    if '--ram-mib' not in options:
        sys.argv.extend(['--ram-mib', '512'])
    Snd.boot_peer = gate != 'absent'
    q = Snd('snd')
    q.planned = list(PLAN[gate]['steps'])
    return q.execute(guarded(GATES[gate], common.Failure))


def main_real(options, gate):
    cls, wu, cb, k5, common = make_real_class()
    gate_args = sys.argv[1:]

    def default(flag, value):
        if flag not in gate_args and not any(item.startswith(flag + '=') for item in gate_args):
            sys.argv.extend([flag, str(value)])
    slot = k5.slot_of(gate_args)
    default('--output', ROOT / f'artifacts/core-snd-{gate}.jsonl')
    default('--ram-mib', 1536)
    default('--cmdline', k5.KERNEL_CMDLINE)
    q = cls('bridge')
    q.planned = list(PLAN[gate]['steps'])
    q.up_args = k5.up_args_for(slot)
    q.extra = dict(ssh_port=k5.ssh_port_for(slot), ready_timeout=int(os.environ.get('K5_READY_TIMEOUT', 600)))
    return q.execute(guarded(GATES[gate], common.Failure))


if __name__ == '__main__':
    sys.exit(main())
