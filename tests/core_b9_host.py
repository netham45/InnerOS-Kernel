#!/usr/bin/env python3
"""Host-only test of scripts/core-b9.py (no VM, no ssh): `selfcheck`, then the desktop gate and the capacity gate run end to end against a scripted fake of the harness (the guest's, the FreeBSD
side's and the core's answers are canned, the clock is a fake one), once all-passing and once with injected findings.  What it proves: the gate code runs (no NameError / wrong key / bad format),
every PLANNED step is attempted, the rows the canned answers satisfy pass, and each injected finding fails exactly its own row (the rest still run).  What it cannot prove: any real behaviour of
KDE, sway, wtype, Mesa or the core: those are the unverified assumptions of the report.

    tests/core_b9_host.py            exit status 0 when everything holds; one JSON summary on stdout
"""
import importlib.util
import io
import json
import shlex
import subprocess
import sys
import types
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]


def load_b9():
    sys.argv = ['core-b9.py']
    spec = importlib.util.spec_from_file_location('core_b9_under_test', ROOT / 'scripts/core-b9.py')
    module = importlib.util.module_from_spec(spec)
    sys.modules[spec.name] = module
    spec.loader.exec_module(module)
    return module


b9 = load_b9()


class FakeClock:
    def __init__(self):
        self.now = 1000.0

    def monotonic(self):
        return self.now

    def sleep(self, seconds):
        self.now += max(seconds, 0.001)

    def time(self):
        return self.now


def desktop_stats(other=900000, hash_=111, panel_dom=0xEFF0F1, wall_dom=0x2060A0, bbox=(0, 0, 1920, 1080), panel_mean=(200, 200, 200), edge=900):
    return dict(w=1920, h=1080, distinct=40000, capped=0, background=wall_dom, other=other, hash=hash_, bbox=list(bbox),
                wall=dict(y0=216, y1=594, x0=192, x1=1728, pixels=500000, dom=wall_dom, dom_pm=20, distinct=30000, capped=0, mean=[30, 90, 170]),
                panel=dict(y0=1032, y1=1076, x0=0, x1=1920, pixels=84480, dom=panel_dom, dom_pm=600, distinct=900, capped=0, mean=list(panel_mean), edge_row=1032, edge_x10=edge))


EMPTY = dict(w=1920, h=1080, distinct=1, capped=0, background=0, other=0, hash=1, bbox=[0, 0, 0, 0],
             wall=dict(y0=0, y1=0, x0=0, x1=0, pixels=0, dom=0, dom_pm=0, distinct=0, capped=0, mean=[0, 0, 0]),
             panel=dict(y0=0, y1=0, x0=0, x1=0, pixels=0, dom=0, dom_pm=0, distinct=0, capped=0, mean=[0, 0, 0]))


class Scenario:
    """Canned answers; `broken` names the findings to inject."""

    def __init__(self, broken=()):
        self.broken = set(broken)
        self.calls = []
        self.typed = []                       # what the wtype calls would type on a US layout, from the model of wtype's own keymap numbering
        self.chords = []

    def fail(self, name):
        return name in self.broken


def make_gate(scenario, mode):
    clock = FakeClock()
    b9.time = clock

    class Fake(b9.B9Gate):
        def __init__(self):
            super().__init__('bridge')
            self.ledger = io.StringIO()
            self.args = types.SimpleNamespace(tier='14', slot=1, ram_mib=3072, host='kvmhost')
            self.blob_sha = 'test'
            self.extra = dict(ssh_port=2312)
            self.planned = list(b9.PLANNED[mode])
            self.gpu_phase = 'baseline'

        def emit(self, row):
            row.setdefault('exit_status', 0)
            row.setdefault('timed_out', False)
            self.ledger.write(json.dumps(row, sort_keys=True) + '\n')

        # --- harness surface the gates use ---
        def wait_ssh(self, limit=600):
            return None

        def gscp_to(self, step, local, remote):
            assert Path(local).exists(), local

        def native_server_dir_setup(self):
            return None

        def run(self, step, command, limit=120, required=True, *, setup_transport=False):
            scenario.calls.append(('run', step, command))
            out = ''
            if step == 'capture-approx-b9-route':
                out = json.dumps(dict(fixture='pa_peer', ok=not scenario.fail('tone'), exact_frames=96000 if not scenario.fail('tone') else 1000, max_abs_diff=1, mean_abs_diff=0.0))
            return dict(stdout=out, stderr='', exit_status=0)

        def spawn(self, step, path, *argv, expected_errno=0, console=True):
            scenario.calls.append(('spawn', step, [path, *argv]))
            assert argv[0].startswith('--uid=') and 'PAMName=login' in argv and any(a.startswith('--setenv=WAYLAND_DISPLAY=/run/lkl-bridge/wayland-0') for a in argv), argv
            assert argv[-2:] == ('/bin/sh', b9.B9_SESSION_SH), argv
            return 77

        def wait(self, step, pid, expected_status=0):
            return dict(pid=pid)

        def bridge(self, step, *args):
            scenario.calls.append(('bridge', step, args))
            if args and args[0] == 'add':
                return dict(eps_live=1)
            if step == 'b9-bridge-before-paste':
                return dict(eps_live=1, relays_opened=0, relays_closed=0, relays_rejected=0, rights_rejected=0, conns_live=1, window_slots=0, window_objs=0)
            if step == 'b9-bridge-after-paste':
                return dict(eps_live=1, relays_opened=2, relays_closed=1 if scenario.fail('relay-leak') else 2, relays_rejected=0, rights_rejected=0, conns_live=1, window_slots=0, window_objs=0)
            leaked = scenario.fail('leak') and step == 'stats-end'
            return dict(eps_live=1, window_slots=3 if leaked else 0, window_objs=0, conns_live=0, rights_out=1)

        def status(self, step):
            return dict(nupcall=1)

        def snd(self, step):
            return dict(streams_live=0, bytes=1)

        def core_alive(self, step):
            return not scenario.fail('dead')

        def check_tone_file(self, step, path, frames=96000):
            return dict(ok=not scenario.fail('tone'))

        def control(self, step, *arguments, required=True):
            scenario.calls.append(('control', step, arguments))
            if arguments[:2] == ('gpu', 'stats'):
                row = dict(operation='gpu', ctx_live=0, ctx_rejected=0, ctx_lost=0, ctx_lost_live=0, blobs_live=0, blobs_mapped_live=0, fences_pending=0)
                if mode == 'capacity':
                    if step == 'b9c-stats-held':
                        row['ctx_live'] = 2
                    elif step == 'b9c-stats-third':
                        row.update(ctx_live=2, ctx_rejected=0 if scenario.fail('no-reject') else 1)
                if mode == 'desktop' and step == 'end-gpu' and scenario.fail('gpu-leak'):
                    row['ctx_live'] = 1
                return [row]
            return []

        def mgmt(self, step, remote, timeout=60):
            scenario.calls.append(('mgmt', step, remote))
            if scenario.fail('no-wtype') and remote.startswith('su -m lkld -c') and b9.WTYPE in remote:
                raise b9.common.Failure(step + ': Compositor does not support the virtual keyboard protocol')
            if scenario.fail('no-grim-idle') and '/tmp/b9-idle.ppm' in remote:
                raise b9.common.Failure(step + ': grim failed')
            if '--diff' in remote:
                weak = scenario.fail('no-window')
                return json.dumps(dict(w=1920, h=1080, diff_pixels=10 if weak else 300000, diff_big=5))
            if '/tmp/ppm_regions' in remote and '.ppm' in remote:
                name = remote.split('/tmp/b9-')[1].split('.ppm')[0]
                if name in ('empty', 'after-logout'):
                    return json.dumps(dict(EMPTY, other=5 if (name == 'after-logout' and scenario.fail('window-stays')) else 0))
                if name == 'idle' and scenario.fail('no-panel'):
                    return json.dumps(desktop_stats(panel_dom=0x2060A0, panel_mean=(30, 90, 170), edge=0))
                return json.dumps(desktop_stats(hash_=hash(name) % 100000 + 7))
            if step.endswith('-gen') and step.startswith('b9-paste-'):
                return 'a' * 64 + '\n%d\n' % b9.PASTE_BYTES
            if step.endswith('-outer-paste') and step.startswith('b9-paste-'):
                return 'rc=0\n' + ('c' if scenario.fail('paste-g2o') and 'direct' in step else 'b') * 64 + '\n%d\n' % b9.PASTE_BYTES
            if remote.startswith('su -m lkld -c') and b9.WTYPE in remote:
                argv = shlex.split(shlex.split(remote)[4])
                assert argv[:3] == ['env', f'XDG_RUNTIME_DIR={b9.cb.SERVER_DIR}', 'WAYLAND_DISPLAY=wayland-0'] and argv[3] == b9.WTYPE, argv
                sent = b9.wtype_model(argv[4:])
                top = 0
                while top < len(sent) and sent[top][0] == 'release' and sent[top][1] == top + 1:
                    top += 1
                events = [(a, c) for a, c, _ in sent[top:]]
                assert top == max(c for _, c in events), (top, events[:4])
                keys = [c for a, c in events if a == 'press' and c not in (b9.KEY_SHIFT,)]
                if any(c in (b9.KEY_ALT, b9.KEY_META, b9.KEY_CTRL) for _, c in events) or events == [('press', b9.KEY_ESC), ('release', b9.KEY_ESC)]:
                    scenario.chords.append(events)
                else:
                    scenario.typed.append(b9.decode_us_layout(events))
            return ''

        def gssh(self, step, remote, limit=300, required=True):
            scenario.calls.append(('gssh', step, remote))
            return self.answer(step, remote)

        # --- guest answers ---
        def answer(self, step, remote):
            s = scenario
            if step == 'grow-root':
                return 'Size 14G\n'
            if step == 'b9-binaries':
                return ''.join(f'have {b}\n' for b in b9.REQUIRED_BINARIES if not (s.fail('no-konsole') and b == 'konsole'))
            if step == 'b9-session-env':
                return 'DBUS_SESSION_BUS_ADDRESS=unix:path=/tmp/dbus-abc,guid=1\nXDG_SESSION_ID=c3\n'
            if step == 'b9-uid':
                return '1000\n'
            if step.endswith('-krunner-wait'):
                return '999\n'
            if step == 'session-list':
                return 'XDG_SESSION_ID=c3\n'
            if step == 'session-show':
                return 'Id=c3\nActive=no\nState=online\nType=wayland\nClass=user\nDesktop=KDE\nSeat=\n'
            if step.startswith('b9-desktop-poll') and s.fail('no-desktop'):
                return 'B9_PROC kwin_wayland pids=100,\nB9_PROC plasmashell pids=\nB9_NESTED display= (no socket)\n'
            if step.startswith('b9-desktop-poll'):
                return 'B9_PROC kwin_wayland pids=100,\nB9_PROC plasmashell pids=200,\nB9_NESTED display=wayland-0\n'
            if step.endswith('-pids-before'):
                return ''
            if step.endswith('-wait') and step.startswith('b9-konsole'):
                return '4242\n' if not ((s.fail('keys') or s.fail('no-wtype')) and 'fallback' not in step) else ''
            if step.startswith('b9-load-konsole-wait') or step.startswith('b9-dolphin-wait'):
                return '4343\n'
            if step.endswith('-fallback-wait'):
                return '4444\n'
            if step == 'b9-konsole-typed-read':
                return 'LKLB942\n' if not s.fail('typed') else ''
            if step == 'b9-dolphin-pids':
                return '4343\n'
            if step == 'b9-clip':
                return 'B9_CLIP ok\n' if not s.fail('clip') else 'B9_CLIP FAIL\n'
            if step.startswith('b9-paste-') and step.endswith('-get'):
                return 'B9_PASTE get mode=x rc=0 bytes=%d sha=%s err=[]\n' % (b9.PASTE_BYTES, ('d' if s.fail('paste-o2g') and 'direct' in step else 'a') * 64)
            if step.startswith('b9-paste-') and step.endswith('-set'):
                return 'B9_PASTE set mode=x rc=0 bytes=%d sha=%s log=[]\n' % (b9.PASTE_BYTES, 'b' * 64)
            if step == 'b9-gpu':
                return 'GPU1:\n\tdeviceName = Virtio-GPU Venus (llvmpipe (LLVM 17))\nB9_GPU index=1 name=Virtio-GPU Venus (llvmpipe (LLVM 17))\n'
            if step == 'b9-vkcube':
                return 'B9_VKCUBE rc=0 display=wayland-0 gpu_index=1 frames=600\nB9_VKCUBE_GPU Selected GPU 1: Virtio-GPU Venus (llvmpipe), type: 4\n' if not s.fail('cube') else 'B9_VKCUBE rc=124\n'
            if step == 'b9-gl':
                return 'B9_GL binary=es2gears_wayland frames=300 renderer=GL_RENDERER = llvmpipe\nB9_GLX display= frames=-1\n'
            if step.startswith('b9-wpctl-'):
                return 'Sinks:\n  * 45. VirtIO SoundCard\n'
            if step == 'b9-default-sink-inspect':
                return 'node.name = "alsa_output.virtio"\nmedia.class = "Audio/Sink"\n' if not s.fail('sink') else 'node.name = "Dummy"\n'
            if step == 'b9-pw-play':
                return 'RC=0\n'
            if step == 'b9-crashes-early':
                return 'B9_CRASH session_log=0 user_journal=0 system_journal_uid=0 kernel_segfault=0\n'
            if step == 'b9-crashes-final':
                return f'B9_CRASH session_log=0 user_journal={1 if s.fail("crash") else 0} system_journal_uid=0 kernel_segfault=0\nplasmashell[1]: crashed\n'
            if step.startswith('b9-load-tick-'):
                units = 'vkcube=active gears=active audio=inactive ' if s.fail('unit') else 'vkcube=active gears=active audio=active '
                kwin = '101' if s.fail('restart') and step == 'b9-load-tick-3' else '100'
                return f'B9_PROC kwin_wayland pids={kwin},\nB9_PROC plasmashell pids=200,\nB9_LOAD units: {units}\nB9_MEM oom_lines=0\n'
            if step == 'b9-load-stop':
                return 'B9_PROC kwin_wayland pids=100,\nB9_PROC plasmashell pids=200,\nB9_LOAD_RESULT vkcube_ok=2 vkcube_bad=0 audio_ok=40 audio_bad=0 gears_frames=900\nB9_MEM oom_lines=0\n'
            if step == 'b9-load-typed-read':
                lines = ''.join(f'LKLB9T{n}\n' for n in range(1, 21)) if not s.fail('load-typing') else ''
                return lines + ('\n20\n' if lines else '\n0\n')
            if step == 'session-after-logout':
                return 'Failed to get session: not known\n---\n' + ('4242 konsole\n' if s.fail('still-running') else '')
            # the capacity gate
            if step == 'b9c-binaries':
                return '/usr/bin/vulkaninfo\n/usr/bin/python3\nhave-vk_hold\ncrw-rw---- renderD128\n'
            if step in ('b9c-first-client', 'b9c-fourth-client'):
                return json.dumps(dict(fixture='vk_hold', ok=True, venus=True, llvmpipe=True, devices=[])) + '\nRC=0\n'
            if step.startswith('b9c-hold-') and step.endswith('-wait'):
                return json.dumps(dict(fixture='vk_hold', ok=True, venus=True, llvmpipe=True, devices=[]))
            if step == 'b9c-third':
                if s.fail('third-hangs'):
                    return 'RC=124\nVKINFO_RC=124\n'
                return json.dumps(dict(fixture='vk_hold', ok=True, venus=False, llvmpipe=True, devices=[dict(name='llvmpipe')])) + '\nRC=0\n\tdeviceName = llvmpipe (LLVM 17)\nVKINFO_RC=0\n'
            return ''

    return Fake(), clock


def run_gate(mode, broken=()):
    scenario = Scenario(broken)
    q, clock = make_gate(scenario, mode)
    gate = dict(desktop=b9.desktop_gate, capacity=b9.capacity_gate)[mode]
    error = None
    try:
        b9.snd.guarded(gate, b9.common.Failure)(q)
    except b9.common.Failure as failure:
        error = str(failure)
    rows = [json.loads(line) for line in q.ledger.getvalue().splitlines()]
    verdicts = {row['step']: row['ok'] for row in rows if row['kind'] == 'assertion' and row['step'] in b9.PLANNED[mode]}
    return dict(scenario=scenario, error=error, verdicts=verdicts, gate_failures=[item['step'] for item in q.gate_failures], attempted=sorted(q.attempted), calls=scenario.calls, rows=rows, seconds=clock.now - 1000.0)


def expect(condition, label, failures):
    if not condition:
        failures.append(label)


def main():
    failures = []
    report = {}
    selfcheck = subprocess.run([sys.executable, str(ROOT / 'scripts/core-b9.py'), 'selfcheck'], capture_output=True, text=True)
    report['selfcheck_ok'] = selfcheck.returncode == 0
    expect(selfcheck.returncode == 0, 'selfcheck', failures)

    for mode in ('desktop', 'capacity'):
        clean = run_gate(mode)
        planned = set(b9.PLANNED[mode])
        report[mode] = dict(error=clean['error'], planned=len(planned), asserted=len(clean['verdicts']), gate_failures=clean['gate_failures'], simulated_seconds=int(clean['seconds']))
        if mode == 'desktop':
            typed = clean['scenario'].typed
            report[mode]['typed'] = typed[:6] + ['...'] + typed[-2:]
            expect(typed[:3] == ['konsole', '\n', b9.TYPED_TEXT + '\n'][:3] or ['konsole', b9.TYPED_TEXT + '\n'] == [t for t in typed if t != '\n'][:2], 'desktop: typed konsole, Return, the command', failures)
            expect(b9.TYPED_TEXT + '\n' in typed and 'dolphin' in typed and any(t.startswith('echo LKLB9T1 >> ') for t in typed), 'desktop: the typed command, dolphin and the load line were typed', failures)
            expect(clean['scenario'].chords and clean['scenario'].chords[0] == b9.chord_events('alt+f2'), 'desktop: the first chord is Alt+F2', failures)
        expect(clean['error'] is None, f'{mode}: clean run raised {clean["error"]}', failures)
        expect(planned <= set(clean['attempted']), f'{mode}: not attempted {sorted(planned - set(clean["attempted"]))}', failures)
        expect(not clean['gate_failures'], f'{mode}: clean run failed {clean["gate_failures"]}', failures)
        expect(all(clean['verdicts'].get(step) for step in planned if step != 'session-root-grown'), f'{mode}: failing rows {[s for s in planned if not clean["verdicts"].get(s)]}', failures)

    # injected findings: each fails exactly its own rows, every planned step is still attempted
    findings = dict(
        desktop=[('no-panel', {'b9-desktop-pixels'}), ('keys', {'b9-konsole-by-keys'}), ('typed', {'b9-konsole-typed'}), ('no-window', {'b9-dolphin-window', 'b9-konsole-typed', 'b9-desktop-changes'}),
                 ('clip', {'b9-clipboard'}), ('paste-o2g', {'b9-paste-outer-to-guest'}), ('paste-g2o', {'b9-paste-guest-to-outer'}), ('relay-leak', {'b9-paste-relays'}), ('cube', {'b9-vkcube-600', 'b9-vkcube-venus-adapter'}), ('sink', {'b9-wireplumber-default-sink'}), ('tone', {'b9-default-route-tone'}),
                 ('crash', {'b9-no-crash-lines'}), ('unit', {'b9-load-survived'}), ('restart', {'b9-load-survived'}), ('load-typing', {'b9-load-typing'}), ('leak', {'b9-no-leak'}),
                 ('gpu-leak', {'b9-no-leak'}), ('window-stays', {'b9-window-gone'}), ('still-running', {'b9-session-logout'})],
        capacity=[('third-hangs', {'b9c-third-clean'}), ('no-reject', {'b9c-third-counters'}), ('dead', {'b9c-third-clean', 'b9c-third-counters', 'end-core-alive'})])
    for mode, cases in findings.items():
        for name, rows in cases:
            result = run_gate(mode, [name])
            failed = {step for step, ok in result['verdicts'].items() if not ok}
            report.setdefault('findings', {})[f'{mode}:{name}'] = sorted(failed)
            expect(failed == rows or (name == 'dead' and rows <= failed), f'{mode}:{name}: failed {sorted(failed)}, expected {sorted(rows)} (error={result["error"]})', failures)
            expect(set(b9.PLANNED[mode]) <= set(result['attempted']) or name == 'dead', f'{mode}:{name}: steps not attempted {sorted(set(b9.PLANNED[mode]) - set(result["attempted"]))}', failures)
    # every shell command the clean runs sent: bash -n for the guest's (ssh login shell is bash), sh -n for the FreeBSD side's (/bin/sh); as_user's inner script too
    shell = dict(checked=0, bad=[])
    for mode in ('desktop', 'capacity'):
        for kind, step, command in run_gate(mode)['calls']:
            if kind not in ('gssh', 'mgmt', 'run') or not isinstance(command, str):
                continue
            commands = [(command, 'bash' if kind == 'gssh' else 'sh')]
            if kind == 'gssh' and ' bash -c ' in command:
                inner = shlex.split(command)[-1]
                commands.append((inner, 'bash'))
            for text, interpreter in commands:
                shell['checked'] += 1
                checked = subprocess.run([interpreter, '-n', '-c', text], capture_output=True, text=True)
                if checked.returncode != 0:
                    shell['bad'].append(dict(step=step, interpreter=interpreter, error=checked.stderr[-200:], command=text[:200]))
    report['shell_commands'] = shell
    expect(not shell['bad'] and shell['checked'] > 100, f'shell syntax of the commands: {shell["bad"][:3]}', failures)
    # exception-handling paths: the desktop never comes up (hard row, journal tail recorded), grim fails for the idle capture, wtype cannot type at all
    result = run_gate('desktop', ['no-desktop'])
    expect(result['error'] is not None and 'b9-desktop-up' in result['error'] and any(r.get('step') == 'b9-desktop-timeout-journal' for r in result['rows']), 'desktop:no-desktop aborts at b9-desktop-up with the journal tail', failures)
    result = run_gate('desktop', ['no-grim-idle'])
    failed = {step for step, ok in result['verdicts'].items() if not ok}
    report['findings']['desktop:no-grim-idle'] = sorted(failed)
    expect(result['error'] is None or 'Independent' in str(result['error']) or result['error'] is None, 'desktop:no-grim-idle runs on', failures)
    expect(failed == {'b9-desktop-pixels', 'b9-desktop-changes'}, f'desktop:no-grim-idle failed {sorted(failed)}', failures)
    result = run_gate('desktop', ['no-wtype'])
    report['findings']['desktop:no-wtype'] = sorted(step for step, ok in result['verdicts'].items() if not ok)
    expect(result['error'] is None and not (set(b9.PLANNED['desktop']) - set(result['attempted'])), f'desktop:no-wtype ran to the end ({result["error"]})', failures)
    expect({'b9-konsole-by-keys'} <= set(report['findings']['desktop:no-wtype']), 'desktop:no-wtype fails the by-keys row', failures)
    # a missing package aborts at its own hard row
    result = run_gate('desktop', ['no-konsole'])
    expect(result['error'] is not None and 'b9-packages' in result['error'], 'desktop:no-konsole aborts at b9-packages', failures)
    report['failures'] = failures
    print(json.dumps(dict(kind='core_b9_host', ok=not failures, report=report), indent=1, sort_keys=True, default=str))
    return 1 if failures else 0


if __name__ == '__main__':
    sys.exit(main())
