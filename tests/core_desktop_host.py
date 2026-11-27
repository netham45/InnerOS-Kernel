#!/usr/bin/env python3
"""Host-only test of scripts/core-desktop.py (no VM, no ssh): `selfcheck`, then the hot-plug gate runs end to end for --server wayland / gpu / audio / all (and once with --session plasma) against a
scripted SIMULATION of the harness: the guest's processes live and die on a fake clock according to which FreeBSD server was killed when (the Wayland client takes SIGBUS after ECONNRESET, Venus
clients abort, the audio probe survives and recovers, ...), the FreeBSD side's answers (kill / restart / counters) and the core's are canned.  Once all-passing, then once per injected finding:
each finding fails exactly the rows it should (the rest still run: every planned row is attempted in every run).  What it proves: the gate code runs (no NameError / wrong key / bad format),
the judging logic of every row, the cycle structure, and that every shell command the gate sends passes `bash -n` (guest) / `sh -n` (FreeBSD).  What it cannot prove: any real behaviour of the
bridge, the core, sway, Mesa, PulseAudio or the guest: those are the unverified assumptions of the report.

    tests/core_desktop_host.py            exit status 0 when everything holds; one JSON summary on stdout
"""
import importlib.util
import io
import json
import re
import shlex
import subprocess
import sys
import types
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]


def load_gate():
    sys.argv = ['core-desktop.py']
    spec = importlib.util.spec_from_file_location('core_desktop_under_test', ROOT / 'scripts/core-desktop.py')
    module = importlib.util.module_from_spec(spec)
    sys.modules[spec.name] = module
    spec.loader.exec_module(module)
    return module


cd = load_gate()


class FakeClock:
    def __init__(self):
        self.now = 1000.0

    def monotonic(self):
        return self.now

    def sleep(self, seconds):
        self.now += max(seconds, 0.001)

    def time(self):
        return self.now


class Proc:
    def __init__(self, start):
        self.start, self.end, self.rc, self.events = start, None, None, []

    def ends(self, at, rc, events=()):
        if self.end is None or at < self.end:
            self.end, self.rc, self.events = at, rc, list(events)


class Sim:
    """The world: the three FreeBSD servers, the guest's session and load programs, and the counters, on a fake clock.  `broken` names the findings to inject."""

    def __init__(self, clock, broken, server):
        self.clock, self.broken, self.server = clock, set(broken), server
        self.up = dict(wayland=True, gpu=True, audio=True)
        self.killed_at = {}
        self.procs = {}                 # name -> Proc
        self.order = []
        self.desktop = None             # (started_at, ended_at|None)
        self.sessions = 0
        self.session_fail_next = None
        self.snd_go = self.snd_go2 = None
        self.baseline_done = False
        self.cycle_spawns = 0
        self.kill_pending_term = False
        self.left_after_term = {}

    def fail(self, name):
        return name in self.broken

    # --- processes ---
    def spawn(self, name):
        now = self.clock.now
        proc = Proc(now)
        self.procs[name] = proc
        if name not in self.order:
            self.order.append(name)
        in_desktop = name in ('vkcube', 'gears')
        if in_desktop and not self.desktop_alive():
            proc.ends(now + 0.3, 1)
        if name == 'blob' and self.fail('load-down'):
            proc.ends(now + 0.3, 1)

    def desktop_alive(self):
        return self.desktop is not None and (self.desktop[1] is None or self.desktop[1] > self.clock.now)

    def alive(self, name):
        p = self.procs.get(name)
        return p is not None and (p.end is None or p.end > self.clock.now)

    def stop_loads(self):
        for p in self.procs.values():
            if p.end is None or p.end > self.clock.now:
                p.ends(self.clock.now, 137)

    def kill(self, servers, sig):
        tk = self.clock.now
        for name in servers:
            if sig == 'TERM' and self.fail('kill-ineffective'):
                self.left_after_term[name] = True
                continue
            self.apply_kill(name, tk)
        return tk

    def apply_kill(self, name, tk):
        self.up[name] = False
        self.killed_at[name] = tk
        self.left_after_term.pop(name, None)
        if name == 'wayland':
            if self.desktop is not None and self.desktop_alive():
                self.desktop = (self.desktop[0], tk + (9.0 if self.fail('wl-desktop-lingers') else 1.2))
            for n, delay, rc in (('vkcube', 1.5, 1), ('gears', 1.4, 1), ('dxvk', 1.6, 1)):
                if n in self.procs:
                    self.procs[n].ends(tk + delay, rc)
            if 'shm' in self.procs and not self.fail('shm-survives'):
                eof = self.fail('shm-eof')
                self.procs['shm'].ends(tk + 1.0, 135, [dict(event='conn_error', errno='EOF' if eof else 'ECONNRESET'), dict(event='sigbus', reset_seen=0 if eof else 1)])
        if name == 'gpu':
            if 'vkcube' in self.procs:
                self.procs['vkcube'].ends(tk + 3.0, 134)
            if 'blob' in self.procs and not self.fail('blob-survives'):
                self.procs['blob'].ends(tk + 3.5, 134)
            if 'dxvk' in self.procs:
                self.procs['dxvk'].ends(tk + 3.2, 134)
            if self.fail('gpu-kill-takes-shm') and 'shm' in self.procs:
                self.procs['shm'].ends(tk + 1.0, 135)
        if name == 'audio' and self.fail('snd-dies') and 'snd' in self.procs:
            self.procs['snd'].ends(tk + 1.0, 1)

    # --- renderings ---
    def status_text(self):
        now = self.clock.now
        lines = [f'HOT_NOW t={now + 5000:.6f}']
        for name in self.order:
            p = self.procs[name]
            if p.end is None or p.end > now:
                lines.append(f'HOT_PROC name={name} pid={100 + self.order.index(name)} alive=1 rc= age=')
            else:
                lines.append(f'HOT_PROC name={name} pid={100 + self.order.index(name)} alive=0 rc={p.rc} age={now - p.end:.2f}')
        stuck = self.fail('d-state') and any(not up for up in self.up.values())
        comm = {'wayland': 'vkcube', 'gpu': 'vk_compute', 'audio': 'snd_probe', 'all': 'vk_compute'}[self.server]
        # a decoy that is always in D (not a client of a killed server: not judged) and, with the finding, a client that stays in D with the same wchan
        lines.append('HOT_DSTATE 5:kjournald:io_sched ' + (f'77:{comm}:fence_wait ' if stuck else f'78:{comm}:fence_wait{int(now) % 5} ' if int(now) % 2 else ''))
        lines.append(f'HOT_DESKTOP weston={"33," if self.desktop_alive() and cd.SESSION_TYPE == "weston" else ""} kwin={"44," if self.desktop_alive() and cd.SESSION_TYPE == "plasma" else ""} '
                     f'plasmashell={"55," if self.desktop_alive() and cd.SESSION_TYPE == "plasma" else ""}')
        return '\n'.join(lines) + '\n'

    def out(self, name):
        now = self.clock.now
        p = self.procs.get(name)
        if p is None:
            return ''
        rows = []
        if name == 'shm':
            rows.append(dict(fixture='wl_keymap_shm', event='ready', size=100, sum=1, connect_ms=2))
            if p.end is not None and p.end <= now:
                rows += [dict(fixture='wl_keymap_shm', **e) for e in p.events]
        if name == 'snd':
            rows.append(dict(fixture='snd_probe', event='ready', mode='hot', kind='streaming'))
            if self.snd_go is not None and now >= self.snd_go + 6 and self.alive('snd'):
                rows.append(dict(fixture='snd_probe', event='down_done', mode='hot', kind='streaming'))
            if self.snd_go2 is not None and now >= self.snd_go2 + 2 and self.alive('snd') and 'audio' in self.killed_at:
                rows.append(dict(fixture='snd_probe', mode='hot', kind='streaming', ok=not self.fail('snd-no-recover'), first_error_errno=0 if self.fail('snd-no-error') else 5, down_start_errno=0, down_prepare_errno=0,
                                 down_new_stream_errno=0 if self.fail('snd-start-ok') else 19, down_new_stream_ms=1500, recover_same_fd_ok=0 if self.fail('snd-no-recover') else 1, recover_new_fd_ok=1))
        return ''.join(json.dumps(r) + '\n' for r in rows)

    def measure_text(self):
        bad = self.baseline_done
        f = self.fail
        bridge = dict(operation='bridge', window_slots=3 if bad and f('leak-bridge') else 0, window_objs=0, conns_live=0, upcalls_armed=1, relays_live=0)
        gpu = dict(operation='gpu', ctx_live=0, blobs_live=0, blobs_mapped_live=1 if bad and f('leak-gpu') else 0, fences_pending=0)
        snd = dict(operation='snd', streams_live=1 if bad and f('leak-snd') else 0)
        status = dict(operation='status', state=2, nkthread=120 if bad and f('leak-kthread') else 100, nupcall=3)
        core = dict(operation='snapshot', mm_vmproj_live=26 if bad and f('leak-vmproj') else 20, mm_attached=20, proc_live=20, linux_user_tasks=47)
        rows = [status, bridge, gpu, snd, core]
        return ''.join(json.dumps(r) + '\n' for r in rows) + f'HOT_FDS {45 if bad and f("leak-fds") else 40}\nHOT_WIRE {5200 if bad and f("leak-wired") else 5000}\nHOT_MLKL {90 if bad and f("leak-mlkl") else 50} 12K\n'


def make_gate(sim, clock):
    cd.time = clock

    class Fake(cd.DesktopGate):
        def __init__(self):
            super().__init__('bridge')
            self.ledger = io.StringIO()
            self.args = types.SimpleNamespace(tier='14', slot=1, ram_mib=2048, host='kvmhost')
            self.blob_sha = 'test'
            self.extra = dict(ssh_port=2312)
            self.ctl_path = '/guest/tools/lklctl/lklctl'
            self.planned = [] if cd.BARE else cd.planned_rows(sim.server)
            self.sent = []

        def emit(self, row):
            row.setdefault('exit_status', 0)
            row.setdefault('timed_out', False)
            self.note_row(row)
            self.ledger.write(json.dumps(row, sort_keys=True, default=str) + '\n')

        def latency(self, seconds, answer):
            clock.now += seconds / 2
            result = answer()
            clock.now += seconds / 2
            return result

        # --- harness surface ---
        def wait_ssh(self, limit=600):
            return None

        def gscp_to(self, step, local, remote):
            assert Path(local).exists(), local

        def native_server_dir_setup(self):
            return None

        def core_alive(self, step):
            return not (sim.fail('dead') and sim.baseline_done)

        def check_tone_file(self, step, path, frames=96000):
            return dict(ok=not sim.fail('tone'))

        def run(self, step, command, limit=120, required=True, *, setup_transport=False):
            self.sent.append(('run', step, command))
            out = ''
            if step.endswith('-measure'):
                out = sim.measure_text()
                if sim.fail('witness') and step == 'hot-c2-measure':
                    self.emit(dict(kind='command', step=step, command=['run'], guest=dict(exit_status=0, timed_out=False, panic_detected=False, witness_detected=True, assertion_detected=False)))
                if sim.fail('panic') and step == 'hot-c2-measure':
                    self.emit(dict(kind='command', step=step, command=['run'], guest=dict(exit_status=0, timed_out=False, panic_detected=True, witness_detected=False, assertion_detected=False)))
            return self.latency(1.0, lambda: dict(stdout=out, stderr='', exit_status=0))

        def spawn(self, step, path, *argv, expected_errno=0, console=True):
            self.sent.append(('spawn', step, [path, *argv]))
            assert argv[0].startswith('--uid=') and 'PAMName=login' in argv and any(a.startswith('--setenv=WAYLAND_DISPLAY=/run/lkl-bridge/wayland-0') for a in argv), argv
            assert argv[-2] == '/bin/sh' and argv[-1] in (cd.WESTON_SESSION_SH, cd.b9m.B9_SESSION_SH), argv
            sim.sessions += 1
            tag = step.split('-')[1]
            first = tag.endswith('a')
            if (sim.fail('session-a-fail') and first) or (sim.fail('session-b-fail') and not first) or not sim.up['wayland']:
                raise cd.common.Failure(step + ': spawn failed (injected)')
            sim.desktop = (clock.now, None)
            return 77

        def wait(self, step, pid, expected_status=0):
            return dict(pid=pid)

        def bridge(self, step, *args):
            if args and args[0] == 'add':
                return dict(eps_live=1)
            return dict(eps_live=1)

        def mgmt(self, step, remote, timeout=60):
            self.sent.append(('mgmt', step, remote))

            def answer():
                if 'HOT_LEFT' in remote:
                    sig = re.search(r'kill -([A-Z]+) --', remote).group(1)
                    names = [n for n, (pidfile, procs) in cd.SERVER_PROCS.items() if pidfile in remote]
                    if '-kill-escalate' in step or sig == 'KILL' or not sim.fail('kill-ineffective'):
                        for n in names:
                            if sim.up[n] or n in sim.left_after_term:
                                sim.apply_kill(n, clock.now)
                    elif sig == 'TERM':
                        for n in names:
                            sim.left_after_term[n] = True
                    left = {n: sim.left_after_term.get(n) for n in names}
                    return ''.join(f'HOT_LEFT {proc}={"1," if left[n] else ""}\n' for n in names for proc in cd.SERVER_PROCS[n][1])
                if 'test -x /opt/ps5wl' in remote:
                    return 'yes\n'
                if 'sway.conf' in remote or ('/opt/ps5wl' in remote and 'nohup' in remote):
                    clock.now += 8.0 if sim.fail('slow-restart') else 1.2
                    sim.up['wayland'] = True
                    return ''
                if 'virgl_test_server' in remote and 'nohup' in remote:
                    clock.now += 8.0 if sim.fail('slow-restart') else 2.6
                    sim.up['gpu'] = True
                    return ''
                if 'lkl-pa' in remote and 'nohup' in remote and 'parec' not in remote:
                    clock.now += 8.0 if sim.fail('slow-restart') else 1.0
                    sim.up['audio'] = True
                    return ''
                if 'ppm_count' in remote or '--stats' in remote:
                    return json.dumps(dict(other=0, hash=1))
                return ''
            return self.latency(0.5, answer)

        def gssh(self, step, remote, limit=300, required=True):
            self.sent.append(('gssh', step, remote))
            return self.latency(0.5, lambda: self.answer(step, remote))

        # --- guest answers ---
        def answer(self, step, remote):
            s = sim
            now = clock.now
            if step == 'hot-c1a-session-clean':
                sim.baseline_done = True          # cycle 1 is the first judged cycle: the baseline is behind us
            if step == 'grow-root':
                return 'Size 14G\n' if cd.SESSION_TYPE == 'plasma' else 'Size 10G\n'
            if step == 'hot-binaries':
                return ''.join(f'have {b}\n' for b in cd.required_binaries())
            if step == 'hot-fixtures-ls':
                return ''.join(f'have {i}\n' for i in range(9))
            if step.endswith('-pid1') and 'proc/1/fd' in remote:
                return '2\n'
            if step.endswith('session-list'):
                return 'XDG_SESSION_ID=c3\n'
            if step.endswith('-session-env'):
                return 'DBUS_SESSION_BUS_ADDRESS=unix:path=/tmp/dbus-abc,guid=1\n'
            if step.endswith('-uid'):
                return '1000\n'
            if step.endswith('-logout'):
                s.desktop = None
                return ''
            if step.endswith('-after-logout'):
                return ''
            if 'hot-guest.sh' in remote:
                if 'stop-loads' in remote:
                    s.stop_loads()
                    return ''
                if ' status' in remote:
                    return s.status_text()
                m = re.search(r'hot-guest.sh out (\w+)', remote)
                if m:
                    return s.out(m.group(1))
                if 'hot-guest.sh spawn' in remote:
                    name = re.search(r'hot-guest.sh spawn (\w+)', remote).group(1)
                    s.spawn(name)
                    return f'HOT_SPAWN name={name} pid=1\n'
                if 'snd-go2' in remote:
                    s.snd_go2 = now
                    return ''
                if 'snd-go' in remote:
                    s.snd_go = now
                    return ''
                if 'pretouch' in remote:
                    return 'HOT_PRETOUCH mb=1500 rc=0 avail_kb=1700000\n'
                if 'control-start' in remote:
                    return 'HOT_CONTROL pid=900 start=555\n'
                if 'control-check' in remote:
                    return 'HOT_CONTROL alive=%d start_ok=%d\n' % ((0, 0) if s.fail('control-dies') and s.baseline_done and s.sessions > 2 else (1, 1))
                if 'hot-guest.sh pid1' in remote:
                    return 'HOT_PID1 comm=systemd start=%s\n' % ('99' if s.fail('pid1-restart') and s.sessions > 2 else '1234')
                return ''
            if '--probe' in remote and cd.WLK in remote:
                if 'down-wl' in step:
                    if sim.up['wayland'] and not sim.fail('new-session-works'):
                        return 'RC=2\n'
                    if sim.fail('new-session-works'):
                        return json.dumps(dict(fixture='wl_keymap_shm', mode='probe', ok=True, connect_ms=2, roundtrip_ms=9, seat=1)) + '\nRC=0\n'
                    return json.dumps(dict(fixture='wl_keymap_shm', mode='probe', ok=False, stage='roundtrip', errno='ECONNRESET', connect_ms=2, elapsed_ms=3500 if sim.fail('new-session-slow') else 40)) + '\nRC=2\n'
                return json.dumps(dict(fixture='wl_keymap_shm', mode='probe', ok=True, connect_ms=2, roundtrip_ms=9, seat=1)) + '\nRC=0\n'
            if 'VKINFO_RC' in remote:
                if sim.fail('vk-segv'):
                    return json.dumps(dict(fixture='vk_hold', ok=False, venus=False, llvmpipe=False)) + '\nRC=139\nSegmentation fault\nVKINFO_RC=139\n'
                if sim.fail('vk-venus-listed'):
                    return json.dumps(dict(fixture='vk_hold', ok=True, venus=True, llvmpipe=True)) + '\nRC=0\n\tdeviceName = Virtio-GPU Venus\nVKINFO_RC=0\n'
                return json.dumps(dict(fixture='vk_hold', ok=True, venus=False, llvmpipe=True)) + '\nRC=0\n\tdeviceName = llvmpipe (LLVM 17)\nVKINFO_RC=0\n'
            if 'outer-vkcube.log' in remote:
                return (f'B9_VKCUBE rc={124 if sim.fail("frames") else 0} display=/run/lkl-bridge/wayland-0 gpu_index=0 frames={cd.FRAMES}\n'
                        'B9_VKCUBE_GPU Selected GPU 0: Virtio-GPU Venus (llvmpipe (LLVM 19.1.7, 256 bits)), type: IntegratedGpu\n')
            if 'hot-rt' in remote and 'wayland-info' in remote:
                return 'interface: zwp_linux_dmabuf_v1\ninterface: xdg_wm_base\ninterface: wl_seat\n'
            if 'b9-guest.sh' in remote:
                if 'b9-guest.sh vkcube' in remote:
                    return f'B9_VKCUBE rc={124 if sim.fail("frames") else 0} display=wayland-1 gpu_index=1 frames={cd.FRAMES}\n'
                if 'b9-guest.sh gpu' in remote:
                    if sim.fail('no-venus') and sim.baseline_done and sim.sessions > 0:
                        return 'B9_GPU index=-1 name=none matched "Venus"\n'
                    return 'GPU1:\n\tdeviceName = Virtio-GPU Venus (llvmpipe (LLVM 17))\nB9_GPU index=1 name=Virtio-GPU Venus (llvmpipe (LLVM 17))\n'
                if 'b9-guest.sh procs' in remote:
                    plasma = s.desktop_alive() and cd.SESSION_TYPE == 'plasma'
                    return (f'B9_PROC kwin_wayland pids={"44," if plasma else ""}\nB9_PROC plasmashell pids={"55," if plasma else ""}\n'
                            f'B9_NESTED display={"wayland-1" if s.desktop_alive() else ""}\n')
                return ''
            if step.startswith('aplay-'):
                return 'RC=0\n'
            return ''

    return Fake()


def run_gate(server, broken=(), session='weston', cycles=3):
    clock = FakeClock()
    cd.SERVER, cd.KILLED, cd.CYCLES, cd.SESSION_TYPE = server, (cd.SERVERS if server == 'all' else (server,)), cycles, session
    for name in ('ROWS', 'CYCLE_LOG'):
        getattr(cd, name).clear()
    cd.STATE.clear()
    cd.CTX.clear()
    sim = Sim(clock, broken, server)
    q = make_gate(sim, clock)
    error = None
    try:
        cd.snd.guarded(cd.hotplug_gate, cd.common.Failure)(q)
    except cd.common.Failure as failure:
        error = str(failure)
    rows = [json.loads(line) for line in q.ledger.getvalue().splitlines()]
    planned = set(cd.planned_rows(server))
    failed = {row['step'] for row in rows if row['kind'] == 'assertion' and row['step'] in planned and not row['ok']}
    return dict(error=error, failed=failed, gate_failures=[item['step'] for item in q.gate_failures], attempted=set(q.attempted), planned=planned, rows=rows, sent=q.sent, seconds=clock.now - 1000.0,
                cycle_rows=[r for r in rows if r['kind'] == 'hotplug-cycle'], summaries=[r for r in rows if r['kind'] == 'hotplug-summary'])


# finding -> (servers it applies to, the rows it must fail; a callable gets the server)
def only(*rows):
    return lambda server: set(rows)


FINDINGS = {
    'wl-desktop-lingers': (('wayland', 'all'), only('hot-wl-desktop-exits')),
    'shm-survives': (('wayland', 'all'), only('hot-wl-shm-sigbus')),
    'shm-eof': (('wayland', 'all'), only('hot-wl-shm-sigbus')),
    'new-session-works': (('wayland', 'all'), only('hot-wl-new-session-fails')),
    'new-session-slow': (('wayland', 'all'), only('hot-wl-new-session-fails')),
    'blob-survives': (('gpu', 'all'), only('hot-gpu-clients-abort')),
    'vk-segv': (('gpu', 'all'), only('hot-gpu-new-vulkan-clean')),
    'vk-venus-listed': (('gpu', 'all'), only('hot-gpu-new-vulkan-clean')),
    'snd-dies': (('audio', 'all'), only('hot-snd-process-survives', 'hot-snd-stream-errors', 'hot-snd-start-error', 'hot-snd-recovers')),
    'snd-no-error': (('audio', 'all'), only('hot-snd-stream-errors')),
    'snd-start-ok': (('audio', 'all'), only('hot-snd-start-error')),
    'snd-no-recover': (('audio', 'all'), only('hot-snd-recovers')),
    'd-state': (cd.SERVERS + ('all',), only('hot-no-d-state')),
    'kill-ineffective': (cd.SERVERS + ('all',), only('hot-kill-effective')),
    'slow-restart': (cd.SERVERS + ('all',), only('hot-restart-5s')),
    'frames': (cd.SERVERS + ('all',), only('hot-frames-60')),
    'tone': (cd.SERVERS + ('all',), only('hot-audio-bit-exact')),
    'no-venus': (cd.SERVERS + ('all',), only('hot-vulkaninfo-venus')),
    'session-a-fail': (cd.SERVERS + ('all',), lambda server: {'hot-session-up', 'hot-load-up'} | ({'hot-isolation'} if server in ('gpu', 'audio') else set())),
    'session-b-fail': (cd.SERVERS + ('all',), only('hot-new-session') if cd.OUTER == 'ps5wl' else only('hot-new-session', 'hot-frames-60')),          # ps5wl: vkcube presents to the outer directly, no session needed
    'load-down': (cd.SERVERS + ('all',), lambda server: {'hot-load-up'} | ({'hot-isolation'} if server in ('wayland', 'audio') else set())),
    'gpu-kill-takes-shm': (('gpu',), only('hot-isolation')),
    'leak-bridge': (cd.SERVERS + ('all',), only('hot-leak-bridge')),
    'leak-gpu': (cd.SERVERS + ('all',), only('hot-leak-gpu')),
    'leak-snd': (cd.SERVERS + ('all',), only('hot-leak-snd')),
    'leak-vmproj': (cd.SERVERS + ('all',), only('hot-leak-vmproj')),
    'leak-wired': (cd.SERVERS + ('all',), only('hot-leak-wired')),
    'leak-mlkl': (cd.SERVERS + ('all',), only('hot-leak-mlkl')),
    'leak-fds': (cd.SERVERS + ('all',), only('hot-leak-kproc-fds')),
    'leak-kthread': (cd.SERVERS + ('all',), only('hot-leak-nkthread')),
    'pid1-restart': (cd.SERVERS + ('all',), only('hot-pid1-control-alive', 'hot-pid1-survives')),
    'control-dies': (cd.SERVERS + ('all',), only('hot-pid1-control-alive', 'hot-pid1-survives')),
    'dead': (cd.SERVERS + ('all',), only('hot-core-alive', 'hot-no-dead-no-panic', 'end-core-alive')),
    'witness': (cd.SERVERS + ('all',), only('hot-witness-clean')),
    'panic': (cd.SERVERS + ('all',), only('hot-no-dead-no-panic')),
}


def expect(condition, label, failures):
    if not condition:
        failures.append(label)


def main():
    failures, report = [], {}
    selfcheck = subprocess.run([sys.executable, str(ROOT / 'scripts/core-desktop.py'), 'selfcheck'], capture_output=True, text=True)
    report['selfcheck_ok'] = selfcheck.returncode == 0
    expect(selfcheck.returncode == 0, 'selfcheck', failures)
    cd.build_static = lambda q, source, remote: (ROOT / source).exists() or (_ for _ in ()).throw(AssertionError(source))
    # clean runs: every planned row attempted and passing, one cycle row per cycle, one summary
    sent_all = []
    for server in cd.SERVERS + ('all',):
        clean = run_gate(server)
        report[server] = dict(error=clean['error'], planned=len(clean['planned']), gate_failures=clean['gate_failures'], simulated_seconds=int(clean['seconds']), cycle_rows=len(clean['cycle_rows']))
        expect(clean['error'] is None, f'{server}: clean run raised {clean["error"]}', failures)
        expect(clean['planned'] <= clean['attempted'], f'{server}: not attempted {sorted(clean["planned"] - clean["attempted"])}', failures)
        expect(not clean['gate_failures'] and not clean['failed'], f'{server}: clean run failed {clean["gate_failures"] or sorted(clean["failed"])}', failures)
        expect(len(clean['cycle_rows']) == 4 and len(clean['summaries']) == 1 and not clean['summaries'][0]['failed_rows'], f'{server}: cycle/summary rows', failures)
        sent_all += clean['sent']
    # the first session of a cycle, the loads and the signals: the kill signals are KILL, KILL, TERM
    clean = run_gate('all')
    signals = [c['sig'] for c in clean['cycle_rows']]
    expect(signals == [ 'KILL', 'KILL', 'KILL', 'TERM'], f'signals {signals}', failures)
    kills = [cmd for kind, step, cmd in clean['sent'] if kind == 'mgmt' and 'HOT_LEFT' in cmd]
    expect(len(kills) == 4 and 'kill -TERM' in kills[3] and 'kill -KILL' in kills[0] and all(p in kills[0] for p in (cd.SERVER_PROCS['wayland'][0], '/tmp/virgl_test_server.pid', '/tmp/lkl-pa.pid')), 'kill commands per cycle', failures)
    # the plasma session type runs through the same code
    plasma = run_gate('wayland', session='plasma', cycles=1)
    report['plasma'] = dict(error=plasma['error'], gate_failures=plasma['gate_failures'])
    expect(plasma['error'] is None and not plasma['gate_failures'] and not plasma['failed'], f'plasma clean run: {plasma["error"] or plasma["gate_failures"]}', failures)
    sent_all += plasma['sent']
    # the bisection modes (HOT_BARE): no rows, one cycle row per cycle (0..N), a summary with the series
    for bare, server in (('session', 'wayland'), ('server', 'all'), ('memfd', 'wayland'), ('import', 'wayland')):
        cd.BARE = bare
        result = run_gate(server, cycles=2)
        cd.BARE = ''
        summary = next((r for r in result['rows'] if r['kind'] == 'hotplug-summary'), {})
        report[f'bare-{bare}'] = dict(error=result['error'], series=summary.get('wire_series'), cycles=len(result['cycle_rows']))
        expect(result['error'] is None and len(result['cycle_rows']) == 3 and len(summary.get('wire_series', [])) == 3, f'bare {bare}: {result["error"]} {summary.get("wire_series")}', failures)
        sent_all += result['sent']
    # injected findings: each fails exactly its own rows, every planned row is still attempted
    report['findings'] = {}
    for name, (servers, rows_for) in FINDINGS.items():
        for server in servers:
            result = run_gate(server, [name])
            want = rows_for(server)
            report['findings'][f'{server}:{name}'] = sorted(result['failed'])
            expect(result['failed'] == want, f'{server}:{name}: failed {sorted(result["failed"])}, expected {sorted(want)} (error={result["error"]})', failures)
            expect(result['planned'] <= result['attempted'], f'{server}:{name}: not attempted {sorted(result["planned"] - result["attempted"])}', failures)
    # every shell command a clean run sent: bash -n for the guest's (ssh login shell is bash) and as_user's inner script, sh -n for FreeBSD's (/bin/sh)
    shell = dict(checked=0, bad=[])
    for kind, step, command in sent_all:
        if kind not in ('gssh', 'mgmt', 'run') or not isinstance(command, str):
            continue
        commands = [(command, 'bash' if kind == 'gssh' else 'sh')]
        if kind == 'gssh' and ' bash -c ' in command:
            commands.append((shlex.split(command)[-1], 'bash'))
        for text, interpreter in commands:
            shell['checked'] += 1
            checked = subprocess.run([interpreter, '-n', '-c', text], capture_output=True, text=True)
            if checked.returncode != 0:
                shell['bad'].append(dict(step=step, interpreter=interpreter, error=checked.stderr[-200:], command=text[:200]))
    report['shell_commands'] = shell
    expect(not shell['bad'] and shell['checked'] > 300, f'shell syntax of the commands: {shell["bad"][:3]} (checked {shell["checked"]})', failures)
    report['failures'] = failures
    print(json.dumps(dict(kind='core_desktop_host', ok=not failures, report=report), indent=1, sort_keys=True, default=str))
    return 1 if failures else 0


if __name__ == '__main__':
    sys.exit(main())
