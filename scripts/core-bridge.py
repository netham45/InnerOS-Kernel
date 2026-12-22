#!/usr/bin/env python3
"""Socket-bridge gates (docs/PS5_WAYLAND_VENUS_PULSE_PLAN.md phase (a)) on the in-kernel core, on a kvmhost slot VM.

    core-bridge.py bridge     fixture PID 1 (kmod_init) + `lklctl bridge add`; Linux fixture bridge_client against the FreeBSD-side peer
                              (fixtures/bridge_peer.c, a native echo server in the VM): bit-exact bulk, churn, server absent -> ECONNRESET and
                              hot reconnect, endpoint cap, endpoint remove/re-add, server killed mid-stream, chaos (kill -9 / restart under
                              load), teardown (HALT/unload) with live connections.  Control: the same client/peer run natively on FreeBSD.
    core-bridge.py relay      pipe relay (B9b, clipboard): Linux pipe ends <-> FreeBSD descriptors both directions byte-exact (1 MiB, 17 MiB, SHA-256), two relays at once,
                              slow / closed reader, writer closing early, peer or guest killed mid-transfer, nine pipes (limit), wrong descriptor shapes, leak and CPU checks.
    core-bridge.py filepool   regular files as wl_shm pools (stock Wine's wayland driver): the FreeBSD server maps a shadow object that is refreshed from the guest file before every
                              message (initial copy, writes through a writable mapping, pwrite, growth, one pool per file, release), on /tmp, a tmpfs and the ext4 scratch disk;
                              refusals (over 256 MiB, device, FIFO, /proc file, write-only, 33rd pool, over 512 MiB total), peer killed mid-run, memfd sharing off, leak checks.
    core-bridge.py selfcheck  no VM: the planned steps of the relay and filepool gates against the q.check() names in their code.

Every gate keeps its assertions in the ledger (artifacts/core-bridge-<gate>.jsonl or --output); the summary record's `qualified`
is authoritative.  Counters checked at the end: bridge opened == closed, no live connection, `lklctl status` kthreads / upcalls back to
baseline (Linux relay threads are LKL kthreads), mem_wired_bytes unchanged, no native descriptor left in the lkl kproc.
"""
import ast
import functools
import hashlib
import importlib.util
import json
import os
from pathlib import Path
import shlex
import sys
import shlex
import subprocess
import time

ROOT = Path(__file__).resolve().parents[1]
_spec = importlib.util.spec_from_file_location('core_k2', Path(__file__).with_name('core-k2.py'))
common = importlib.util.module_from_spec(_spec)
sys.modules[_spec.name] = common
_spec.loader.exec_module(common)

# Only this gate's fixtures (the shared builder takes its lists from these module globals for an unknown stage name).
common.ASM_FIXTURES = ()
common.C_FIXTURES = ('kmod_init', 'bridge_client', 'wayland_probe', 'bridge_shm_client', 'bridge_memfd_client', 'bridge_relay_client', 'bridge_pool_client', 'wayland_shm_client', 'memfd_kcopy')

sys.path.insert(0, str(ROOT / 'scripts/kvm-kmod'))
from k6_probes import default_key   # noqa: E402

GUEST = common.GUEST
SERVER_DIR = '/var/run/lkl-desktop'
PEER = '/tmp/bridge_peer'
CLIENT_NATIVE = '/tmp/bridge_client_native'
WPROBE_NATIVE = '/tmp/wayland_probe_native'
SHM_PEER = '/tmp/bridge_shm_peer'
MFD_PEER = '/tmp/bridge_memfd_peer'
RELAY_PEER = '/tmp/bridge_relay_peer'
RELAY_NAME = 'relay-0'
RELAY_GUEST = '/run/lkl-bridge/relay-0'
WLSHM_NATIVE = '/tmp/wayland_shm_client_native'
PPM_COUNT = '/tmp/ppm_count'
SWAY_USER = 'lkld'
GUEST_PATH = '/run/lkl-bridge/wayland-0'
SERVER_NAME = 'wayland-0'
CHAOS_SECONDS = int(os.environ.get('BRIDGE_CHAOS_SECONDS', 60))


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


class Bridge(common.Qualification):
    def setup(self):
        super().setup()
        # Native side of the test: the peer, the control client, the chaos script, built in the VM from the same sources.
        self.invoke('sync-bridge-fixtures', 'sync', 'fixtures/bridge_peer.c', 'fixtures/bridge_client.c', 'fixtures/bridge_chaos.sh', 'fixtures/wayland_probe.c', 'fixtures/bridge_shm_peer.c', 'fixtures/bridge_memfd_peer.c', 'fixtures/bridge_relay_peer.c', 'fixtures/bridge_pool_peer.c', 'fixtures/wayland_shm_client.c', 'fixtures/ppm_count.c')
        self.run('build-bridge-native',
                 f'cd {GUEST}/fixtures && cc -O2 -o {PEER} bridge_peer.c && cc -O2 -o {CLIENT_NATIVE} bridge_client.c && cc -O2 -o {WPROBE_NATIVE} wayland_probe.c && cc -O2 -o {SHM_PEER} bridge_shm_peer.c && cc -O2 -o {MFD_PEER} bridge_memfd_peer.c && cc -O2 -o {RELAY_PEER} bridge_relay_peer.c && cc -O2 -o {POOL_PEER} bridge_pool_peer.c && cc -O2 -o {WLSHM_NATIVE} wayland_shm_client.c && cc -O2 -o {PPM_COUNT} ppm_count.c && '
                 f'cp bridge_chaos.sh /tmp/bridge_chaos.sh && chmod 755 /tmp/bridge_chaos.sh', 120, setup_transport=True)
        self.run('server-dir', f'pkill -9 bridge_peer; pkill -9 -x sway; rm -rf {SERVER_DIR} && mkdir -p {SERVER_DIR} && chmod 755 {SERVER_DIR}', required=False)
        self.seen = {}

    # ---- helpers -------------------------------------------------------------------------------------------------

    def mgmt(self, step, remote, timeout=60):
        """A command in its own management ssh session.  `run` wraps its script in timeout(1), a reaper that waits for every descendant, so a
        background server started inside it would hold `run` until the deadline: servers are started here with nohup and all stdio redirected."""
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
        self.mgmt(step, f'nohup {PEER} {SERVER_DIR} {SERVER_NAME} {" ".join(extra)} </dev/null >/tmp/bridge_peer.log 2>&1 & echo $! > /tmp/bridge_peer.pid; '
                        f'sleep 0.4; test -S {SERVER_DIR}/{SERVER_NAME}')

    def kill_peer(self, step, sig='TERM'):
        self.run(step, f'kill -{sig} $(cat /tmp/bridge_peer.pid) 2>/dev/null; sleep 0.3; true', required=False)

    def bridge(self, step, *args):
        rows = self.control(step, 'bridge', *args)
        row = next((r for r in reversed(rows) if r.get('operation') == 'bridge'), None)
        self.check(step + '-result', row is not None, rows, blocked=True)
        return row

    def status(self, step):
        rows = self.control(step, 'status')
        row = next((r for r in rows if r.get('operation') == 'status'), None)
        self.check(step + '-schema', row is not None, rows, blocked=True)
        return row

    def native_server_dir_setup(self):
        self.run('server-user', f'pw useradd {SWAY_USER} -m -s /bin/sh 2>/dev/null; chown {SWAY_USER} {SERVER_DIR}; chmod 755 {SERVER_DIR}', required=False)

    def kproc_fds(self, step):
        out = self.run(step, "p=$(ps -axo pid,comm | awk '$2==\"lkl\"{print $1; exit}'); procstat -f $p | wc -l").get('stdout', '').strip()
        self.check(step + '-count', out.isdigit() and int(out) > 0, out)
        return int(out)

    def client(self, step, *args, status=0, spawn_only=False):
        """Run bridge_client in the guest; return its JSON row (or the pid when spawn_only)."""
        pid = self.spawn(step, self.fixture_dir_linux + '/bridge_client-linux', GUEST_PATH, *args, console=True)
        if spawn_only:
            return pid
        self.wait(step, pid, expected_status=None)
        return self.collect(step, expected=1)[0]

    def collect(self, step, expected=1, timeout=30, fixture='bridge_client'):
        deadline = time.monotonic() + timeout
        while True:
            text = self.logs(step + '-out')
            rows = parse_rows(text, fixture)
            seen = self.seen.get(fixture, 0)
            if len(rows) - seen >= expected:
                self.seen[fixture] = seen + expected
                return rows[seen:seen + expected]
            if time.monotonic() >= deadline:
                self.check(step + '-output', False, dict(have=len(rows) - seen, want=expected, tail=text[-1500:]))
            time.sleep(0.3)


def bridge_gate(q):
    # --- boot is done; baseline counters before any endpoint ---
    base = q.status('baseline')
    base_fds = q.kproc_fds('baseline-fds')
    add = q.bridge('add-endpoint', 'add', '--dir', SERVER_DIR, '--name', SERVER_NAME, '--guest', GUEST_PATH, '--mode', '0666', '--max-conn', '8')
    q.check('endpoint-added', add.get('eps_live') == 1 and add.get('id', 0) != 0, add)
    time.sleep(2.0)       # the Linux side creates the listener from the config irq

    # --- control: the same client against the same peer, natively on FreeBSD ---
    q.start_peer('control-peer')
    native = q.run('control-echo', f'{CLIENT_NATIVE} {SERVER_DIR}/{SERVER_NAME} echo 33554432 7')
    row = parse_rows(native.get('stdout', ''), 'bridge_client')
    q.check('control-echo-ok', bool(row) and row[-1].get('ok') is True, native)
    q.emit(dict(kind='control', step='native-echo', result=row[-1] if row else None))
    q.kill_peer('control-peer-stop')

    # --- server absent: the Linux listener is up, the connection must be reset, never hang/EOF ---
    q.kill_peer('ensure-absent', 'KILL')
    q.run('absent-unlink', f'rm -f {SERVER_DIR}/{SERVER_NAME}')
    r = q.client('absent-reset', 'reset-expect')
    q.check('absent-reset-econnreset', r.get('ok') is True and r.get('result') == 'reset' and r.get('errno') in (104, 32), r)   # ECONNRESET, or EPIPE when the send races the reset: both end the client, EOF would not
    st = q.bridge('stats-absent', 'stats')
    q.check('absent-open-failed-counted', st.get('open_failed', 0) >= 1 and st.get('conns_live') == 0, st)

    # --- hot connect: the very next connection works with the server back (no remove/add) ---
    q.start_peer('peer-up')
    r = q.client('echo-1m', 'echo', '1048576', '11')
    q.check('echo-1m', r.get('ok') is True and r.get('echoed') == 1048576 and r.get('after_half_close') == 'eof', r)
    r = q.client('echo-64m', 'echo', str(64 << 20), '13')
    q.check('echo-64m', r.get('ok') is True and r.get('echoed') == 64 << 20, r)
    q.emit(dict(kind='measurement', step='echo-64m', mib_per_s=r.get('mib_per_s'), seconds=r.get('seconds')))
    st = q.bridge('stats-echo', 'stats')
    q.check('bytes-both-ways', st.get('bytes_to_server', 0) >= (65 << 20) and st.get('bytes_from_server', 0) >= (65 << 20), st)

    # --- churn ---
    before = q.bridge('stats-before-churn', 'stats')
    r = q.client('churn-500', 'churn', '500')
    q.check('churn-500', r.get('ok') is True and r.get('bad') == 0, r)
    after = q.bridge('stats-after-churn', 'stats')
    q.check('churn-counts', after['opened'] - before['opened'] == 500 and after['closed'] - before['closed'] == 500 and after['conns_live'] == 0, [before, after])

    # --- endpoint cap (max_conn 8): later connections are reset, earlier ones keep working ---
    r = q.client('many-12', 'many', '12')
    q.check('cap-8', r.get('good') == 8 and r.get('reset') == 4, r)

    # --- server killed mid-stream: the client must see ECONNRESET promptly, then work again after the server returns ---
    pid = q.client('hold-kill', 'hold', '8', spawn_only=True)
    time.sleep(2.5)
    q.kill_peer('midstream-kill', 'KILL')
    q.wait('hold-kill', pid, expected_status=None)
    r = q.collect('hold-kill', 1)[0]
    q.check('midstream-reset', r.get('survived') is False and r.get('end') == 'reset' and r.get('pings', 0) > 10, r)
    q.start_peer('peer-restart')
    r = q.client('after-restart-echo', 'echo', '4194304', '17')
    q.check('after-restart-echo', r.get('ok') is True, r)

    # --- endpoint removal and re-add with the server up ---
    rem = q.bridge('remove-endpoint', 'remove', '--id', str(add['id']))
    q.check('endpoint-removed', rem.get('eps_live') == 0, rem)
    time.sleep(2.5)
    r = q.client('removed-endpoint-connect', 'echo', '1024')
    q.check('removed-endpoint-refuses', r.get('ok') is False, r)
    add2 = q.bridge('re-add-endpoint', 'add', '--dir', SERVER_DIR, '--name', SERVER_NAME, '--guest', GUEST_PATH, '--mode', '0666', '--max-conn', '16')
    q.check('re-add-new-id', add2.get('eps_live') == 1 and add2['id'] != add['id'], [add, add2])
    time.sleep(2.0)
    r = q.client('re-added-echo', 'echo', '2097152', '19')
    q.check('re-added-echo', r.get('ok') is True, r)

    # --- chaos: four reconnecting clients under load while the server is killed and restarted underneath them ---
    q.kill_peer('chaos-stop-peer')
    pids = [q.client(f'chaos-client-{i}', 'chaos', str(CHAOS_SECONDS + 10), str(100 + i), spawn_only=True) for i in range(4)]
    chaos = q.run('chaos-run', f'/tmp/bridge_chaos.sh {PEER} {SERVER_DIR} {SERVER_NAME} {CHAOS_SECONDS}', CHAOS_SECONDS + 120)
    cyc = parse_rows(chaos.get('stdout', ''), 'bridge_chaos')
    q.check('chaos-cycles', bool(cyc) and cyc[-1].get('cycles', 0) >= 20, chaos.get('stdout'))
    for i, pid in enumerate(pids):
        q.wait(f'chaos-client-{i}', pid, expected_status=None)
    results = q.collect('chaos', 4, timeout=60)
    for i, r in enumerate(results):
        q.check(f'chaos-client-ok-{i}', r.get('ok') is True and r.get('exchanges', 0) > 0 and r.get('corrupt') == 0 and r.get('timeouts') == 0, r)
    q.emit(dict(kind='measurement', step='chaos', cycles=cyc[-1]['cycles'], results=results))
    st = q.bridge('stats-chaos', 'stats')
    q.check('chaos-no-live-conns', st.get('conns_live') == 0 and st['opened'] == st['closed'], st)
    q.check('chaos-no-rights-rejections', st.get('rights_rejected') == 0, st)

    # --- the guest and the bridge are still fine: one more clean exchange against a fresh server ---
    q.start_peer('final-peer')
    r = q.client('final-echo', 'echo', '8388608', '23')
    q.check('final-echo', r.get('ok') is True, r)
    q.kill_peer('final-peer-stop')

    # --- leaks: kthreads (Linux relay threads are LKL kthreads), upcalls, wired memory, native descriptors ---
    time.sleep(3.0)
    end = q.status('end-state')
    q.check('end-kthreads-baseline', end['nkthread'] <= base['nkthread'] + 2, dict(base=base, end=end))   # +acceptor +config worker slack
    q.check('end-upcalls-zero', end['nupcall'] == base['nupcall'], dict(base=base, end=end))
    q.check('end-wired-unchanged', end['mem_wired_bytes'] == base['mem_wired_bytes'], dict(base=base, end=end))
    q.check('end-kproc-fds', q.kproc_fds('end-fds') <= base_fds + 1, dict(base=base_fds))   # +1: the directory descriptor of the endpoint

    # --- teardown with a live connection: HALT must drain and unload must succeed (the generic cleanup does both and records the result) ---
    q.start_peer('teardown-peer')
    q.client('teardown-hold', 'hold', '30', spawn_only=True)
    time.sleep(2.0)
    st = q.bridge('stats-teardown', 'stats')
    q.check('teardown-live-conn', st.get('conns_live') == 1, st)


def start_sway(q, step):
    q.mgmt(step, f'id {SWAY_USER} >/dev/null 2>&1 || pw useradd -n {SWAY_USER} -m -s /bin/sh; echo "output HEADLESS-1 resolution 1920x1080 position 0,0" > /tmp/sway.conf; chmod 644 /tmp/sway.conf; rm -f {SERVER_DIR}/wayland-* {SERVER_DIR}/sway-ipc.*; '
                 f'nohup su -m {SWAY_USER} -c "env XDG_RUNTIME_DIR={SERVER_DIR} WLR_BACKENDS=headless WLR_RENDERER=pixman WLR_LIBINPUT_NO_DEVICES=1 /usr/local/bin/sway -c /tmp/sway.conf" '
                 f'</dev/null >/tmp/sway.log 2>&1 & echo $! > /tmp/sway.pid; '
                 f'for i in 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16 17 18 19 20; do for f in {SERVER_DIR}/wayland-[0-9]*; do case $f in *.lock) continue;; esac; '
                 f'if test -S $f; then test $f = {SERVER_DIR}/wayland-0 || ln -sf $(basename $f) {SERVER_DIR}/wayland-0; exit 0; fi; done; sleep 0.5; done; cat /tmp/sway.log; exit 1')


def kill_sway(q, step, sig='KILL'):
    q.run(step, f'kill -{sig} $(cat /tmp/sway.pid) 2>/dev/null; pkill -{sig} -x sway 2>/dev/null; sleep 0.5; true', required=False)


def wayland_gate(q):
    """The bridge against a REAL compositor (FreeBSD sway 1.12 headless/pixman, stock package): same wire client natively (control) and as a guest process."""
    base = q.status('baseline')
    base_fds = q.kproc_fds('baseline-fds')
    q.native_server_dir_setup()
    q.run('install-sway', 'env ASSUME_ALWAYS_YES=yes pkg install -y sway', 900, required=False)       # a fresh slot overlay has no compositor
    add = q.bridge('add-wayland', 'add', '--dir', SERVER_DIR, '--name', 'wayland-0', '--guest', '/run/lkl-bridge/wayland-0', '--mode', '0666', '--max-conn', '16')
    q.check('wayland-endpoint-added', add.get('eps_live') == 1, add)
    time.sleep(2.0)
    need = 'wl_compositor,wl_shm,xdg_wm_base,wl_seat,wl_output'
    start_sway(q, 'sway-start')
    native = q.run('control-probe', f'{WPROBE_NATIVE} {SERVER_DIR}/wayland-0 --require {need} --repeat 20')
    nrows = parse_rows(native.get('stdout', ''), 'wayland_probe')
    q.check('control-probe-ok', bool(nrows) and nrows[-1].get('ok') is True, native)
    native_ifaces = sorted(g['interface'] for g in nrows[-1]['globals'])
    q.emit(dict(kind='control', step='native-wayland-globals', globals=native_ifaces))

    def guest_probe(step, repeat):
        pid = q.spawn(step, q.fixture_dir_linux + '/wayland_probe-linux', '/run/lkl-bridge/wayland-0', '--require', need, '--repeat', str(repeat), console=True)
        q.wait(step, pid, expected_status=None)
        return q.collect(step, 1, fixture='wayland_probe')[0]

    r = guest_probe('guest-probe', 100)
    q.check('guest-probe-ok', r.get('ok') is True and r.get('rounds') == 100, r)
    gifaces = sorted(g['interface'] for g in r['globals'])
    q.check('globals-identical-to-native', gifaces == native_ifaces, dict(native=native_ifaces, guest=gifaces))

    # hot plug with the real compositor: kill it (SIGKILL: stale socket), the guest client fails cleanly, restart, the next client works
    for i in range(6):
        kill_sway(q, f'sway-kill-{i}')
        r = guest_probe(f'probe-no-compositor-{i}', 1)
        q.check(f'probe-no-compositor-{i}-fails-cleanly', r.get('ok') is False and r.get('rounds') == 0 and r.get('fail', 0) != 0, r)
        start_sway(q, f'sway-restart-{i}')
        r = guest_probe(f'probe-after-restart-{i}', 20)
        q.check(f'probe-after-restart-{i}-ok', r.get('ok') is True and r.get('rounds') == 20, r)
    st = q.bridge('stats-hotplug', 'stats')
    q.check('hotplug-no-live-conns', st.get('conns_live') == 0 and st['opened'] == st['closed'], st)
    q.check('hotplug-no-rights-rejections', st.get('rights_rejected') == 0, st)
    kill_sway(q, 'sway-stop', 'TERM')
    time.sleep(3.0)
    end = q.status('end-state')
    q.check('end-kthreads-baseline', end['nkthread'] <= base['nkthread'] + 2, dict(base=base, end=end))
    q.check('end-upcalls-zero', end['nupcall'] == base['nupcall'], dict(base=base, end=end))
    q.check('end-wired-unchanged', end['mem_wired_bytes'] == base['mem_wired_bytes'], dict(base=base, end=end))
    q.check('end-kproc-fds', q.kproc_fds('end-fds') <= base_fds + 1, dict(base=base_fds))


def start_shm_peer(q, step, *extra):
    q.mgmt(step, f'pkill -9 bridge_shm_peer; rm -f {SERVER_DIR}/shm-0; nohup {SHM_PEER} {SERVER_DIR} shm-0 {" ".join(extra)} </dev/null >/tmp/bridge_shm_peer.log 2>&1 & '
                 f'echo $! > /tmp/bridge_shm_peer.pid; sleep 0.4; test -S {SERVER_DIR}/shm-0')


def shm_gate(q):
    """Shared memory over the bridge: FreeBSD SHM objects arrive as Linux files (window slots), mapped shared; both directions coherent, no copy."""
    base = q.status('baseline')
    base_fds = q.kproc_fds('baseline-fds')
    add = q.bridge('add-shm', 'add', '--dir', SERVER_DIR, '--name', 'shm-0', '--guest', '/run/lkl-bridge/shm-0', '--mode', '0666', '--max-conn', '8')
    q.check('shm-endpoint-added', add.get('eps_live') == 1, add)
    time.sleep(2.0)

    def shm_client(step, *args):
        pid = q.spawn(step, q.fixture_dir_linux + '/bridge_shm_client-linux', '/run/lkl-bridge/shm-0', *args, console=True)
        q.wait(step, pid, expected_status=None)
        return q.collect(step, 1, fixture='bridge_shm_client')[0]

    start_shm_peer(q, 'shm-peer-rw', '--size', '1048576', '--seed', '11')
    r = shm_client('shm-rw')
    q.check('shm-rw', r.get('ok') is True and r.get('coherent_s2c') == 1 and r.get('coherent_c2s') == 1 and r.get('exec_refused') == 1 and r.get('import_grow_refused') == 1, r)
    st = q.bridge('stats-shm-rw', 'stats')
    q.check('shm-rw-counters', st.get('rights_in', 0) >= 1 and st.get('rights_rejected') == 0 and st.get('conns_live') == 0, st)
    time.sleep(1.0)
    st = q.bridge('stats-shm-rw-released', 'stats')
    q.check('shm-rw-slot-released', st.get('window_slots') == 0 and st.get('window_bytes') == 0, st)
    # large sparse-ish object (64 MiB) shared and verified
    start_shm_peer(q, 'shm-peer-big', '--size', str(64 << 20), '--seed', '21')
    r = shm_client('shm-big')
    q.check('shm-big', r.get('ok') is True and r.get('size') == 64 << 20, r)
    # read-only object: cannot be mapped writable
    start_shm_peer(q, 'shm-peer-ro', '--size', '65536', '--seed', '31', 'ro')
    r = shm_client('shm-ro')
    q.check('shm-ro', r.get('ok') is True and r.get('ro') == 1 and r.get('ro_write_refused') == 1, r)
    # revoke on disconnect: the server closes right after the exchange; the guest's mapping must raise SIGBUS, the guest process survives
    start_shm_peer(q, 'shm-peer-revoke', '--size', '131072', '--seed', '41', '--die-after-ok')
    r = shm_client('shm-revoke', 'revoke')
    q.check('shm-revoke-sigbus', r.get('ok') is True and r.get('sigbus') == 1, r)
    # a descriptor with nothing to share (wlroots: /dev/null in wl_keyboard.keymap NO_KEYMAP) arrives as an inert /dev/null of the guest's own, the connection lives
    st0 = q.bridge('stats-before-null', 'stats')
    start_shm_peer(q, 'shm-peer-null', '--null')
    r = shm_client('shm-null', 'null')
    q.check('shm-null-inert', r.get('ok') is True and r.get('is_null') == 1 and r.get('alive') == 1, r)
    time.sleep(0.5)
    st = q.bridge('stats-after-null', 'stats')
    q.check('shm-null-counters', st.get('rights_inert', 0) == st0.get('rights_inert', 0) + 1 and st.get('rights_rejected') == st0.get('rights_rejected') and st.get('conns_live') == 0, dict(before=st0, after=st))
    st = q.bridge('stats-before-hotplug', 'stats')
    # hot disconnect/reconnect of the server with live mappings, repeated
    for i in range(10):
        start_shm_peer(q, f'shm-peer-cycle-{i}', '--size', '262144', '--seed', str(50 + i))
        r = shm_client(f'shm-cycle-{i}')
        q.check(f'shm-cycle-{i}', r.get('ok') is True, r)
        q.kill_peer(f'shm-peer-kill-{i}', 'KILL') if False else q.mgmt(f'shm-peer-kill-{i}', 'pkill -9 bridge_shm_peer; true')
    time.sleep(2.0)
    st = q.bridge('stats-end', 'stats')
    q.check('shm-end-no-slots', st.get('window_slots') == 0 and st.get('window_bytes') == 0 and st.get('conns_live') == 0, st)
    end = q.status('end-state')
    q.check('end-kthreads-baseline', end['nkthread'] <= base['nkthread'] + 2, dict(base=base, end=end))
    q.check('end-upcalls-zero', end['nupcall'] == base['nupcall'], dict(base=base, end=end))
    q.check('end-wired-unchanged', end['mem_wired_bytes'] == base['mem_wired_bytes'], dict(base=base, end=end))
    q.check('end-kproc-fds', q.kproc_fds('end-fds') <= base_fds + 1, dict(base=base_fds))


def start_mfd_peer(q, step, *extra):
    q.mgmt(step, f'pkill -9 bridge_memfd_peer; rm -f {SERVER_DIR}/mfd-0; nohup {MFD_PEER} {SERVER_DIR} mfd-0 {" ".join(extra)} </dev/null >/tmp/bridge_memfd_peer.log 2>&1 & '
                 f'echo $! > /tmp/bridge_memfd_peer.pid; sleep 0.4; test -S {SERVER_DIR}/mfd-0')


def memfd_gate(q):
    """memfd over the bridge: a guest memfd is ordinary guest RAM until it is sent over the bridge; sending it moves its content into a FreeBSD SHM object the
    FreeBSD server maps (sparse, sealed, truncatable, never executable from then on).  memfd_shm=off (an endpoint with --no-memfd-shm) never moves them."""
    base = q.status('baseline')
    base_fds = q.kproc_fds('baseline-fds')
    add = q.bridge('add-mfd', 'add', '--dir', SERVER_DIR, '--name', 'mfd-0', '--guest', '/run/lkl-bridge/mfd-0', '--mode', '0666', '--max-conn', '8')
    q.check('memfd-endpoint-added', add.get('eps_live') == 1, add)
    time.sleep(2.0)

    def client(step, *args):
        pid = q.spawn(step, q.fixture_dir_linux + '/bridge_memfd_client-linux', *args, console=True)
        q.wait(step, pid, expected_status=None)
        return q.collect(step, 1, fixture='bridge_memfd_client')[0]

    def stats_clean(step):
        time.sleep(1.0)
        st = q.bridge(step, 'stats')
        return st.get('window_slots') == 0 and st.get('window_objs') == 0 and st.get('window_bytes') == 0 and st.get('conns_live') == 0, st

    # semantics without any server: a memfd that was never sent is an ordinary one in every respect (nothing refused, no host object)
    r = client('memfd-local', 'local')
    q.check('memfd-local', r.get('ok') is True and all(r.get(k) == 0 for k in ('diff_exec_refused', 'diff_mprotect_x', 'diff_private_rw', 'diff_punch', 'diff_dontunmap', 'diff_private_exec')), r)
    good, st = stats_clean('stats-memfd-local')
    q.check('memfd-local-released', good, st)

    def wired(step):
        out = q.run(step, 'sysctl -n vm.stats.vm.v_wire_count').get('stdout', '').strip()
        return int(out) if out.isdigit() else None

    # memfd-heavy load that never crosses (a browser's buffers): 128 MiB of populated memfds are guest RAM and take no host page and no window slot.  The FreeBSD system's
    # wired count may move by 4096 pages (16 MiB) from unrelated work; the memfds as host objects would be 32768.
    time.sleep(2.0)
    before_wired = wired('memfd-heavy-wired-before')
    pid = q.spawn('memfd-heavy', q.fixture_dir_linux + '/bridge_memfd_client-linux', 'heavy', '128', console=True)
    ready = q.collect('memfd-heavy', 1, timeout=60, fixture='bridge_memfd_client')[0]
    time.sleep(2.0)
    held_wired = wired('memfd-heavy-wired-held')
    st = q.bridge('stats-memfd-heavy', 'stats')
    q.wait('memfd-heavy', pid, expected_status=None)
    r = q.collect('memfd-heavy', 1, fixture='bridge_memfd_client')[0]
    q.check('memfd-heavy-unwired', ready.get('ok') is True and ready.get('bytes') == 128 << 20 and r.get('ok') is True and before_wired is not None and held_wired is not None
            and held_wired - before_wired < 4096 and st.get('window_slots') == 0 and st.get('window_objs') == 0 and st.get('window_bytes') == 0,
            dict(ready=ready, result=r, wired_before=before_wired, wired_held=held_wired, stats=st))

    for scenario, size, seed in (('fill', 1 << 20, None), ('cross', 1 << 20, None), ('survive', 1 << 20, None), ('grow', 262144, None), ('sparse', 1 << 30, None)):
        extra = ('--die-after-ok',) if scenario == 'survive' else ()
        start_mfd_peer(q, f'memfd-peer-{scenario}', *extra)
        calls = q.bridge(f'stats-before-{scenario}', 'stats').get('calls', 0)
        r = client(f'memfd-{scenario}', '/run/lkl-bridge/mfd-0', scenario, '--size', str(size))
        q.check(f'memfd-{scenario}', r.get('ok') is True, r)
        if scenario == 'survive':
            q.check('memfd-survive-no-sigbus', r.get('sigbus') == 0, r)
        out = q.mgmt(f'memfd-peer-log-{scenario}', 'cat /tmp/bridge_memfd_peer.log')
        rows = parse_rows(out, 'bridge_memfd_peer')
        served = [x for x in rows if x.get('event') == 'served']
        q.check(f'memfd-{scenario}-peer', len(served) == 1 and served[0].get('rc') == 0, rows)
        if scenario == 'sparse' and served:
            delta = served[0].get('wired_delta')
            # three touched 64 KiB chunks = 48 wired pages; anything near the object's 262144 pages would mean the whole object was wired.  The counter is the FreeBSD system's wired total, so the
            # chunks the earlier steps released (asynchronously) can lower the delta (25 and 30 were seen with the same 3 chunks): only 'not the whole object' is the check
            q.check('memfd-sparse-wired', isinstance(delta, int) and delta < 4096, dict(delta=delta))
        good, st = stats_clean(f'stats-memfd-{scenario}')
        q.check(f'memfd-{scenario}-released', good, st)
        # a connection that waits for the server is asleep: a few lines cost tens of bridge calls (a receiver waking itself made 100000 and more per scenario)
        q.check(f'memfd-{scenario}-bridge-quiet', st.get('calls', 0) - calls < 2000, dict(before=calls, after=st.get('calls')))

    # wired-page balance (G-H1: the leak that shm_unmap's EINVAL on merged kernel_map entries caused): ten rounds, each a fresh guest process that creates a 16 MiB memfd, fills it, sends it
    # (every chunk becomes a host window) and drops it (round 0 is an unjudged warm-up: the first process pays one-time costs; the baseline is taken after it).  The FreeBSD system's wired page count
    # must stay where it was (+-512 pages over the ten judged rounds, 2 s settle: the leak was +4130 pages PER round, so 41k over ten; background drift measured +122 / +149 on an idle 14.4 VM) and
    # no window slot, object or byte may be left.
    start_mfd_peer(q, 'memfd-peer-rounds')
    time.sleep(2.0)
    wired('memfd-wire-before')
    wire_before, series, round_ok = None, [], True
    rounds = int(os.environ.get('BRIDGE_WIRE_ROUNDS', '10'))       # 10 judged rounds; a long run (200) tells a plateau from a slow leak
    for i in range(rounds + 1):
        r = client(f'memfd-rounds-{i}', '/run/lkl-bridge/mfd-0', 'fill', '--size', str(16 << 20))
        round_ok = round_ok and r.get('ok') is True
        time.sleep(2.0)
        series.append(wired(f'memfd-wire-round-{i}'))
    wire_before, wire_after = series[0], series[-1]
    q.emit(dict(kind='diagnostic', step='memfd-wire-series', series=series))
    q.check('memfd-wire-balance', round_ok and wire_before is not None and wire_after is not None and abs(wire_after - wire_before) <= 512, dict(before=wire_before, after=wire_after, per_round=series if len(series) <= 40 else series[:5] + series[-5:] + [min(series), max(series)], rounds=rounds, tolerance=512))
    good, st = stats_clean('stats-memfd-wire-balance')
    q.check('memfd-wire-balance-slots', good, st)
    # kernel-side copies into / out of a MAP_SHARED mapping of a FreeBSD-backed memfd (libpulse receives audio straight into its memfd pool): recv/read INTO untouched and touched chunks, across page and 64 KiB chunk boundaries,
    # send/write OUT OF it, and a concurrent truncate-shrink / punch-hole; byte-exact, no EFAULT (the uaccess path used to refuse VM_PFNMAP pages: hostshm_policy / ext_user/uaccess.c pin)
    start_mfd_peer(q, 'memfd-peer-kcopy')
    pid = q.spawn('memfd-kcopy', q.fixture_dir_linux + '/memfd_kcopy-linux', '/run/lkl-bridge/mfd-0', console=True)
    q.wait('memfd-kcopy', pid, expected_status=None)
    row = q.collect('memfd-kcopy', 1, fixture='memfd_kcopy')[0]
    q.check('memfd-kernel-copy', row.get('ok') is True and row.get('errno') == 0 and row.get('checks', 0) >= 9, row)
    good, st = stats_clean('stats-memfd-kernel-copy')
    q.check('memfd-kernel-copy-released', good, st)

    # a memfd that cannot move is a POOL source: the server gets a NON-executable shadow with the same content (pattern, stores through the mapping, a store followed by munmap).
    # exec: memfd_create("wine-mapping", MFD_EXEC), what Proton-GE / Arch Wine back wl_shm pools with; it stays exec-capable inside the guest.  private: a memfd that also has a private mapping.
    for variant in ('exec', 'private'):
        before = q.bridge(f'stats-before-{variant}', 'stats')
        start_pool_peer(q, f'memfd-peer-{variant}', 'mfd-0')
        pid = q.spawn(f'memfd-{variant}', q.fixture_dir_linux + '/bridge_pool_client-linux', '/run/lkl-bridge/mfd-0', 'memfd', variant, console=True)
        q.wait(f'memfd-{variant}', pid, expected_status=None)
        r = q.collect(f'memfd-{variant}', 1, fixture='bridge_pool_client')[0]
        served = [x for x in parse_rows(q.mgmt(f'memfd-{variant}-peer-log', 'cat /tmp/bridge_pool_peer.log; pkill -9 bridge_pool_peer; true'), 'bridge_pool_peer') if x.get('event') == 'served']
        st = q.bridge(f'stats-after-{variant}', 'stats')
        for _ in range(20):             # the pool ends with the connection, its shadow object with the memfd's last reference
            if st.get('conns_live') == 0 and st.get('pool_released') == st.get('pool_opened') and st.get('window_objs') == 0:
                break
            time.sleep(1.0)
            st = q.bridge(f'stats-after-{variant}-again', 'stats')
        q.check(f'memfd-{variant}-pooled', r.get('ok') is True and r.get('initial') == 1 and r.get('commit_mmap') == 1 and r.get('munmap_store') == 1 and len(served) == 1 and served[0].get('bad') == 0
                and served[0].get('end') == 'quit' and st.get('pool_opened', 0) == before.get('pool_opened', 0) + 1 and st.get('pool_released') == st.get('pool_opened') and st.get('pool_refused') == before.get('pool_refused', 0)
                and st.get('rights_rejected') == before.get('rights_rejected', 0), dict(client=r, peer=served, before=before, after=st))
        q.check(f'memfd-{variant}-closed', st.get('opened') == before.get('opened', 0) + 1 and st.get('closed') == st.get('opened') and st.get('conns_live') == 0 and st.get('window_objs') == 0, dict(before=before, after=st))

    # hot server restarts with live memfds: ten cycles
    for i in range(10):
        start_mfd_peer(q, f'memfd-peer-cycle-{i}')
        r = client(f'memfd-cycle-{i}', '/run/lkl-bridge/mfd-0', 'fill', '--size', '262144')
        q.check(f'memfd-cycle-{i}', r.get('ok') is True, r)
        q.mgmt(f'memfd-peer-kill-{i}', 'pkill -9 bridge_memfd_peer; true')
    good, st = stats_clean('stats-memfd-cycles')
    q.check('memfd-cycles-released', good, st)

    # memfd_shm=off: replace the endpoint by one that opted out; memfds never move (and are not sendable)
    q.bridge('remove-mfd', 'remove', '--id', str(add.get('id')))
    off = q.bridge('add-mfd-off', 'add', '--dir', SERVER_DIR, '--name', 'mfd-0', '--guest', '/run/lkl-bridge/mfd-0', '--mode', '0666', '--no-memfd-shm')
    q.check('memfd-off-endpoint-added', off.get('eps_live') == 1, off)
    time.sleep(2.0)
    r = client('memfd-off-local', 'local')
    q.check('memfd-off-local', r.get('ok') is True and r.get('diff_exec_refused') == 0 and r.get('diff_private_rw') == 0, r)
    good, st = stats_clean('stats-memfd-off')
    q.check('memfd-off-no-objects', good, st)
    q.bridge('remove-mfd-off', 'remove', '--id', str(off.get('id')))

    time.sleep(2.0)
    end = q.status('end-state')
    q.check('end-kthreads-baseline', end['nkthread'] <= base['nkthread'] + 2, dict(base=base, end=end))
    q.check('end-upcalls-zero', end['nupcall'] == base['nupcall'], dict(base=base, end=end))
    q.check('end-wired-unchanged', end['mem_wired_bytes'] == base['mem_wired_bytes'], dict(base=base, end=end))
    q.check('end-kproc-fds', q.kproc_fds('end-fds') <= base_fds + 1, dict(base=base_fds))


def memfdshort_gate(q):
    """A page fault and a write() into a crossed memfd while the host has no page for the new chunk: the waiter must not keep the CPU (one LKL CPU).
    The shortage is modelled by the test blob's boot knobs win_short_ms=3000 win_short_off_kib=4096 (core/bridge/window.c test_short)."""
    add = q.bridge('add-mfd', 'add', '--dir', SERVER_DIR, '--name', 'mfd-0', '--guest', '/run/lkl-bridge/mfd-0', '--mode', '0666', '--max-conn', '8')
    q.check('memfdshort-endpoint-added', add.get('eps_live') == 1, add)
    time.sleep(2.0)
    start_mfd_peer(q, 'memfd-peer-short')
    pid = q.spawn('memfd-short', q.fixture_dir_linux + '/bridge_memfd_client-linux', '/run/lkl-bridge/mfd-0', 'short', console=True)
    q.wait('memfd-short', pid, expected_status=None)
    r = q.collect('memfd-short', 1, fixture='bridge_memfd_client')[0]
    q.check('memfdshort-cpu-free', r.get('max_gap_ms', 1e9) < 500, r)
    q.check('memfdshort-waited', r.get('ok') is True and r.get('fault_ms', 0) >= 2500 and r.get('copy_ms', 0) >= 2000, r)
    time.sleep(1.0)
    st = q.bridge('stats-memfdshort', 'stats')
    q.check('memfdshort-released', st.get('window_slots') == 0 and st.get('window_objs') == 0 and st.get('window_bytes') == 0, st)


def wlshm_gate(q):
    """A real wl_shm client through the bridge: the guest's memfd (a FreeBSD shared-memory object) becomes the compositor's wl_shm pool, the FreeBSD
    sway renders the guest's pixels, and a screenshot by the compositor's own tooling (grim) shows both colours the client wrote in place.  Control: the
    same client natively on FreeBSD."""
    base = q.status('baseline')
    base_fds = q.kproc_fds('baseline-fds')
    q.native_server_dir_setup()
    q.run('install-sway-grim', 'env ASSUME_ALWAYS_YES=yes pkg install -y sway grim', 900, required=False)
    add = q.bridge('add-wayland', 'add', '--dir', SERVER_DIR, '--name', 'wayland-0', '--guest', '/run/lkl-bridge/wayland-0', '--mode', '0666', '--max-conn', '16')
    q.check('wlshm-endpoint-added', add.get('eps_live') == 1, add)
    time.sleep(2.0)
    start_sway(q, 'sway-start')
    c1, c2 = '0x00c832', '0xc83200'

    def shot(step):
        out = q.mgmt(step, f'rm -f /tmp/shot.ppm; su -m {SWAY_USER} -c "env XDG_RUNTIME_DIR={SERVER_DIR} WAYLAND_DISPLAY=wayland-0 /usr/local/bin/grim -t ppm /tmp/shot.ppm" '
                           f'&& /tmp/ppm_count /tmp/shot.ppm {c1} {c2}', 60)
        rows = [json.loads(x) for x in out.splitlines() if x.startswith('{')]
        return rows[-1]['counts'] if rows else None

    # control: the same client on the compositor's own platform
    q.mgmt('native-client-start', f'nohup {WLSHM_NATIVE} {SERVER_DIR}/wayland-0 --hold-ms 14000 </dev/null >/tmp/wlshm_native.log 2>&1 & sleep 3.5')
    n1 = shot('native-shot-1')
    time.sleep(7.0)
    n2 = shot('native-shot-2')
    time.sleep(5.0)
    nlog = q.mgmt('native-client-log', 'cat /tmp/wlshm_native.log')
    nrow = [json.loads(x) for x in nlog.splitlines() if x.startswith('{')]
    q.check('wlshm-control', bool(nrow) and nrow[-1].get('ok') is True and n1 and n1[0] >= 50000 and n1[1] < 100 and n2 and n2[1] >= 50000 and n2[0] < 100,
            dict(shot1=n1, shot2=n2, log=nlog))
    time.sleep(1.0)
    before = q.bridge('stats-before-guest', 'stats')

    # the guest client: its memfd reaches the compositor as a FreeBSD shared-memory object
    pid = q.spawn('wlshm-guest', q.fixture_dir_linux + '/wayland_shm_client-linux', '/run/lkl-bridge/wayland-0', '--hold-ms', '14000', console=True)
    time.sleep(3.0)
    g1 = shot('guest-shot-1')
    time.sleep(7.0)
    g2 = shot('guest-shot-2')
    q.wait('wlshm-guest', pid, expected_status=None)
    r = q.collect('wlshm-guest', 1, fixture='wayland_shm_client')[0]
    q.check('wlshm-guest-client', r.get('ok') is True and r.get('error') == 0 and r.get('closed') == 0 and r.get('memfd') == 1, r)
    q.check('wlshm-guest-pixels-1', g1 is not None and g1[0] >= 50000 and g1[1] < 100, dict(shot=g1))
    q.check('wlshm-guest-pixels-2', g2 is not None and g2[1] >= 50000 and g2[0] < 100, dict(shot=g2))
    time.sleep(1.0)
    st = q.bridge('stats-after-guest', 'stats')
    q.check('wlshm-guest-export-counted', st.get('rights_out', 0) >= before.get('rights_out', 0) + 1 and st.get('rights_rejected') == 0, dict(before=before, after=st))
    q.check('wlshm-guest-released', st.get('window_slots') == 0 and st.get('window_objs') == 0 and st.get('window_bytes') == 0 and st.get('conns_live') == 0, st)

    # a regular file as the pool (stock Wine's wayland driver sends an unlinked file it mmaps): the bridge gives the compositor a shadow shared-memory object, refreshed from the file
    # before every message; the compositor renders both colours the client writes in place, like the memfd run above
    before = q.bridge('stats-before-plain', 'stats')
    pid = q.spawn('wlshm-guest-plain', q.fixture_dir_linux + '/wayland_shm_client-linux', '/run/lkl-bridge/wayland-0', '--no-memfd', '--hold-ms', '14000', console=True)
    time.sleep(3.0)
    p1 = shot('plain-shot-1')
    time.sleep(7.0)
    p2 = shot('plain-shot-2')
    q.wait('wlshm-guest-plain', pid, expected_status=None)
    r = q.collect('wlshm-guest-plain', 1, fixture='wayland_shm_client')[0]
    q.check('wlshm-plain-pooled', r.get('ok') is True and r.get('error') == 0 and r.get('closed') == 0 and r.get('memfd') == 0 and r.get('sent_pool') == 1, r)
    q.check('wlshm-plain-pixels-1', p1 is not None and p1[0] >= 50000 and p1[1] < 100, dict(shot=p1))
    q.check('wlshm-plain-pixels-2', p2 is not None and p2[1] >= 50000 and p2[0] < 100, dict(shot=p2))
    time.sleep(1.0)
    st = q.bridge('stats-after-plain', 'stats')
    for _ in range(20):             # the pool ends with the connection, its shadow object with the file's last reference
        if st.get('conns_live') == 0 and st.get('pool_released') == st.get('pool_opened') and st.get('window_objs') == 0:
            break
        time.sleep(1.0)
        st = q.bridge('stats-after-plain-again', 'stats')
    q.check('wlshm-plain-counters', st.get('pool_opened', 0) == before.get('pool_opened', 0) + 1 and st.get('pool_released') == st.get('pool_opened') and st.get('pool_refused') == before.get('pool_refused', 0)
            and st.get('rights_rejected') == before.get('rights_rejected', 0) and st.get('window_objs') == 0 and st.get('conns_live') == 0, dict(before=before, after=st))
    pr = q.run('control-probe-after', f'{WPROBE_NATIVE} {SERVER_DIR}/wayland-0 --require wl_shm,xdg_wm_base --repeat 5')
    prow = parse_rows(pr.get('stdout', ''), 'wayland_probe')
    q.check('wlshm-compositor-alive', bool(prow) and prow[-1].get('ok') is True, pr)

    kill_sway(q, 'sway-stop', 'TERM')
    time.sleep(3.0)
    good, st = (lambda s: (s.get('window_slots') == 0 and s.get('window_objs') == 0 and s.get('conns_live') == 0, s))(q.bridge('stats-end', 'stats'))
    q.check('wlshm-end-clean', good, st)
    end = q.status('end-state')
    q.check('end-kthreads-baseline', end['nkthread'] <= base['nkthread'] + 2, dict(base=base, end=end))
    q.check('end-upcalls-zero', end['nupcall'] == base['nupcall'], dict(base=base, end=end))
    q.check('end-wired-unchanged', end['mem_wired_bytes'] == base['mem_wired_bytes'], dict(base=base, end=end))
    q.check('end-kproc-fds', q.kproc_fds('end-fds') <= base_fds + 1, dict(base=base_fds))


RELAY_MIB = 1 << 20
RELAY_KEYS = ('relays_opened', 'relays_closed', 'relay_bytes_to_guest', 'relay_bytes_to_server', 'relays_rejected', 'rights_in', 'rights_out', 'rights_rejected')

# Every q.check() name of relay_gate, in execution order.  `selfcheck` (and the summary record's planned list) compare it with the literal names in the code.
RELAY_STEPS = [
    'relay-endpoint-added', 'relay-idle-cpu-baseline',
    'to-guest-exact', 'to-guest-exact-counters', 'to-guest-big', 'to-guest-big-counters',
    'to-server-exact', 'to-server-exact-counters', 'to-server-big', 'to-server-big-counters',
    'guest-read-end', 'guest-read-end-counters',
    'both-at-once', 'both-at-once-counters',
    'slow-reader', 'slow-reader-counters',
    'reader-closes-epipe-event', 'reader-closes-cpu', 'reader-closes', 'reader-closes-follow-up', 'reader-closes-counters',
    'writer-closes-early', 'writer-closes-early-counters', 'writer-closes-early-to-guest', 'writer-closes-early-to-guest-counters',
    'parent-dies-ts-live', 'parent-dies-ts', 'parent-dies-ts-released', 'parent-dies-tg-live', 'parent-dies-tg', 'parent-dies-tg-released', 'parent-dies-new-peer', 'parent-dies-new-peer-counters',
    'guest-dies-ts-flowing', 'guest-dies-ts', 'guest-dies-ts-released', 'guest-dies-tg-flowing', 'guest-dies-tg', 'guest-dies-tg-released',
    'nine-pipes', 'nine-pipes-counters', 'nine-pipes-recovers',
    'fifo-relayed', 'fifo-relayed-counters', 'bad-shape-socket', 'bad-shape-file',
    'relay-end-counters', 'end-window-slots', 'end-kthreads-baseline', 'end-upcalls-zero', 'end-wired-unchanged', 'end-kproc-fds', 'end-cpu-idle']


@functools.lru_cache(maxsize=None)
def relay_pattern_sha(size, seed):
    """Host-side SHA-256 of pat(seed, 0..size) (the fixtures' pattern): an expectation independent of both fixtures' own hashing."""
    h = hashlib.sha256()
    try:
        import numpy as np
    except ImportError:
        np = None
    step = 1 << 20
    for off in range(0, size, step):
        n = min(step, size - off)
        if np is not None:
            i = np.arange(off, off + n, dtype=np.uint64) + np.uint64(seed)
            h.update(((i * np.uint64(0x9e3779b97f4a7c15)) >> np.uint64(53)).astype(np.uint8).tobytes())
        else:
            h.update(bytes((((i + seed) * 0x9e3779b97f4a7c15 & 0xffffffffffffffff) >> 53) & 0xff for i in range(off, off + n)))
    return h.hexdigest()


def ps_seconds(text):
    """FreeBSD ps cputime ([days-][hh:]mm:ss[.cc]) in seconds, or None."""
    text = text.strip().split()[0] if text.strip() else ''
    days = 0.0
    if '-' in text:
        d, text = text.split('-', 1)
        days = float(d) * 86400
    try:
        return days + sum(float(part) * 60 ** k for k, part in enumerate(reversed(text.split(':'))))
    except ValueError:
        return None


def lkl_cpu_sample(q, step, seconds=3):
    """CPU time the lkl process (and each of its threads) used in `seconds`, sampled inside the VM around one sleep."""
    # per-thread rows: tid/tdname on 11.4/14.4, lwp/comm on 11.0 (ps there has no tid / tdname keyword); never fails the command
    ps = "ps -o time= -p $p; o=$(ps -H -o tid,time,tdname -p $p 2>/dev/null) && echo \"$o\" || ps -H -o lwp,time,comm -p $p 2>&1"
    out = q.run(step, "p=$(ps -axo pid,comm | awk '$2==\"lkl\"{print $1; exit}'); echo pid=$p; " + ps + f"; echo ---; sleep {seconds}; " + ps + "; true", seconds + 60).get('stdout', '')
    first, _, second = out.partition('---')

    def parse(part):
        total, threads = None, {}
        for n, line in enumerate(part.splitlines()):
            fields = line.split()
            if not fields or fields[0].startswith('pid=') or fields[0] in ('TID', 'LWP', 'TIME'):
                continue
            if total is None and len(fields) == 1:
                total = ps_seconds(fields[0])
            elif len(fields) >= 2 and fields[0].isdigit() and ':' in fields[1]:
                threads[fields[0]] = (' '.join(fields[2:]), ps_seconds(fields[1]))
        return total, threads

    t1, th1 = parse(first)
    t2, th2 = parse(second)
    deltas = {tid: dict(name=th2[tid][0], cpu=round(th2[tid][1] - th1[tid][1], 3)) for tid in th2 if tid in th1 and th1[tid][1] is not None and th2[tid][1] is not None}
    total = None if t1 is None or t2 is None else round(t2 - t1, 3)
    q.check(step + '-parsed', total is not None, out)
    return dict(total=total, seconds=seconds, threads=deltas, bridge_threads={k: v for k, v in deltas.items() if 'bridge' in v['name'].lower()})


def start_relay_peer(q, step, *extra):
    q.mgmt(step, f'pkill -9 bridge_relay_peer; rm -f {SERVER_DIR}/{RELAY_NAME}; nohup {RELAY_PEER} {SERVER_DIR} {RELAY_NAME} {" ".join(extra)} </dev/null >/tmp/bridge_relay_peer.log 2>&1 & '
                 f'echo $! > /tmp/bridge_relay_peer.pid; sleep 0.4; test -S {SERVER_DIR}/{RELAY_NAME}')


def relay_peer_rows(q, step):
    return parse_rows(q.mgmt(step, 'cat /tmp/bridge_relay_peer.log'), 'bridge_relay_peer')


def relay_gate(q):
    """Pipes over the bridge: a Linux pipe end in the guest is copied to / from a FreeBSD descriptor in the server (RELAY).  The peer (fixtures/bridge_relay_peer.c)
    and the client (fixtures/bridge_relay_client.c) check every byte against a seeded pattern and hash it; the gate checks the same SHA-256 on the host, the bridge
    counters of every scenario (exact bytes, opened == closed, no live relay or connection afterwards) and, at the end, the usual leak baselines."""
    base = q.status('baseline')
    base_fds = q.kproc_fds('baseline-fds')
    add = q.bridge('add-relay', 'add', '--dir', SERVER_DIR, '--name', RELAY_NAME, '--guest', RELAY_GUEST, '--mode', '0666', '--max-conn', '8')
    q.check('relay-endpoint-added', add.get('eps_live') == 1, add)
    time.sleep(2.0)
    ub = q.bridge('relay-baseline-stats', 'stats')
    S = dict(st=ub, rej=0, n=0, idle=None, dumped=False)

    def thread_dump(step):
        """Diagnostic only (never asserted): the core's host-thread dump, so a kernel-thread count above baseline can be attributed."""
        out = q.run(step, f'{q.ctl_path} snapshot core --threads 2>&1', required=False).get('stdout', '')
        q.emit(dict(kind='diag', step=step, text=(out[out.find('thr-dump begin'):] if 'thr-dump begin' in out else out)[-16000:]))

    thread_dump('relay-threads-baseline')

    def uniq(step):
        S['n'] += 1
        return f'{step}-{S["n"]}'

    def spawn(step, *args):
        return q.spawn(step, q.fixture_dir_linux + '/bridge_relay_client-linux', RELAY_GUEST, *args, console=True)

    def finish(step, pid):
        q.wait(step, pid, expected_status=None)
        return q.collect(step, 1, fixture='bridge_relay_client')[0]

    def client(step, *args):
        return finish(step, spawn(step, *args))

    def delta(st0, st1):
        return {k: st1.get(k, 0) - st0.get(k, 0) for k in RELAY_KEYS}

    def settle(step, timeout=45):
        """Poll until no relay, no connection, upcalls and kernel threads back to baseline (or the deadline): (settled, stats, status)."""
        deadline = time.monotonic() + timeout
        while True:
            st = q.bridge(uniq(step), 'stats')
            nk = q.status(uniq(step + '-status'))
            good = st.get('relays_live') == 0 and st.get('conns_live') == 0 and st.get('upcalls_armed') == ub.get('upcalls_armed') and nk['nkthread'] <= base['nkthread'] + 2
            if good or time.monotonic() >= deadline:
                if not good and not S.get('dumped'):
                    S['dumped'] = True
                    thread_dump(step + '-threads')
                return good, st, nk
            time.sleep(1.0)

    def wait_peer_event(step, name, timeout=60):
        deadline = time.monotonic() + timeout
        while True:
            rows = [r for r in relay_peer_rows(q, uniq(step)) if r.get('event') == name]
            if rows or time.monotonic() >= deadline:
                return rows
            time.sleep(1.0)

    def wait_event(step, name, timeout=90):
        """An event row of the guest client (printed while it runs)."""
        deadline = time.monotonic() + timeout
        while True:
            rows = [r for r in parse_rows(q.logs(uniq(step)), 'bridge_relay_event') if r.get('event') == name]
            if rows or time.monotonic() >= deadline:
                return rows[-1] if rows else None

    def wait_bytes(step, key, st0, want, timeout=90):
        deadline = time.monotonic() + timeout
        while True:
            st = q.bridge(uniq(step), 'stats')
            if st.get(key, 0) - st0.get(key, 0) >= want or time.monotonic() >= deadline:
                return st if st.get(key, 0) - st0.get(key, 0) >= want else None
            time.sleep(0.5)

    def xfer(tag, mode, size, seed, peer_extra=(), client_extra=()):
        """One peer, one client run, settle: (client row, counter delta, settled, stats, status, peer rows)."""
        start_relay_peer(q, f'relay-peer-{tag}', *peer_extra)
        st0 = S['st']
        r = client(f'relay-{tag}', mode, '--size', str(size), '--seed', str(seed), *client_extra)
        good, st1, nk = settle(f'relay-{tag}-settle')
        S['st'] = st1
        return r, delta(st0, st1), good, st1, nk, relay_peer_rows(q, f'relay-peer-{tag}-log')

    def counters_ok(d, good, st, n, to_guest=0, to_server=0, rin=0, rout=0):
        return good and st.get('relays_live') == 0 and d['relays_opened'] == n and d['relays_closed'] == n and d['relay_bytes_to_guest'] == to_guest \
            and d['relay_bytes_to_server'] == to_server and d['rights_in'] == rin and d['rights_out'] == rout and d['rights_rejected'] == 0 and d['relays_rejected'] == 0

    # ---- idle control: the lkl process while nothing is connected ----
    S['idle'] = lkl_cpu_sample(q, 'relay-cpu-idle')
    q.check('relay-idle-cpu-baseline', S['idle']['total'] <= 0.6, S['idle'])

    # ---- server -> guest bytes (the guest sends a Linux pipe WRITE end: wl_data_offer.receive) ----
    def to_guest_exact():
        r, d, good, st, nk, rows = xfer('tg-exact', 'tg', RELAY_MIB, 11)
        exp = relay_pattern_sha(RELAY_MIB, 11)
        ev = [x for x in rows if x.get('event') == 'tg']
        q.check('to-guest-exact', r.get('ok') is True and r.get('bytes') == RELAY_MIB and r.get('eof') == 1 and r.get('mismatch_at') == -1 and r.get('sha256') == exp and r.get('peer_sha256') == exp
                and r.get('peer_written') == RELAY_MIB and len(ev) == 1 and ev[0].get('sha256') == exp and ev[0].get('errno') == 0, dict(client=r, peer=ev, expected_sha256=exp))
        q.check('to-guest-exact-counters', counters_ok(d, good, st, 1, to_guest=RELAY_MIB, rout=1), dict(delta=d, stats=st, status=nk, settled=good))

    def to_guest_big():
        size = 17 * RELAY_MIB
        r, d, good, st, nk, rows = xfer('tg-big', 'tg', size, 21)
        exp = relay_pattern_sha(size, 21)
        ev = [x for x in rows if x.get('event') == 'tg']
        q.check('to-guest-big', r.get('ok') is True and r.get('bytes') == size and r.get('eof') == 1 and r.get('mismatch_at') == -1 and r.get('sha256') == exp and r.get('peer_sha256') == exp
                and len(ev) == 1 and ev[0].get('sha256') == exp, dict(client=r, peer=ev, expected_sha256=exp))
        q.check('to-guest-big-counters', counters_ok(d, good, st, 1, to_guest=size, rout=1), dict(delta=d, stats=st, status=nk, settled=good))

    # ---- guest -> server bytes (the server sends a FreeBSD pipe WRITE end: wl_data_source.send) ----
    def to_server_exact():
        r, d, good, st, nk, rows = xfer('ts-exact', 'ts', RELAY_MIB, 31)
        exp = relay_pattern_sha(RELAY_MIB, 31)
        ev = [x for x in rows if x.get('event') == 'ts']
        q.check('to-server-exact', r.get('ok') is True and r.get('bytes') == RELAY_MIB and r.get('sha256') == exp and r.get('peer_sha256') == exp and r.get('peer_read') == RELAY_MIB and r.get('peer_ok') == 1
                and len(ev) == 1 and ev[0].get('ok') == 1 and ev[0].get('eof') == 1 and ev[0].get('bad_at') == -1 and ev[0].get('sha256') == exp, dict(client=r, peer=ev, expected_sha256=exp))
        q.check('to-server-exact-counters', counters_ok(d, good, st, 1, to_server=RELAY_MIB, rin=1), dict(delta=d, stats=st, status=nk, settled=good))

    def to_server_big():
        size = 17 * RELAY_MIB
        r, d, good, st, nk, rows = xfer('ts-big', 'ts', size, 41)
        exp = relay_pattern_sha(size, 41)
        ev = [x for x in rows if x.get('event') == 'ts']
        q.check('to-server-big', r.get('ok') is True and r.get('bytes') == size and r.get('sha256') == exp and r.get('peer_sha256') == exp and r.get('peer_read') == size and len(ev) == 1 and ev[0].get('ok') == 1
                and ev[0].get('sha256') == exp, dict(client=r, peer=ev, expected_sha256=exp))
        q.check('to-server-big-counters', counters_ok(d, good, st, 1, to_server=size, rin=1), dict(delta=d, stats=st, status=nk, settled=good))

    # the guest sends the READ end of its pipe: the bytes then flow guest -> server (design point 1, FMODE_READ only)
    def guest_read_end():
        size = 256 * 1024
        r, d, good, st, nk, rows = xfer('rd', 'rd', size, 51)
        exp = relay_pattern_sha(size, 51)
        ev = [x for x in rows if x.get('event') == 'rd']
        q.check('guest-read-end', r.get('ok') is True and r.get('bytes') == size and r.get('sha256') == exp and r.get('peer_read') == size and len(ev) == 1 and ev[0].get('ok') == 1 and ev[0].get('sha256') == exp,
                dict(client=r, peer=ev, expected_sha256=exp))
        q.check('guest-read-end-counters', counters_ok(d, good, st, 1, to_server=size, rout=1), dict(delta=d, stats=st, status=nk, settled=good))

    # two relays at once on ONE connection, three rounds
    def both_at_once():
        size, rounds = 2 * RELAY_MIB, 3
        r, d, good, st, nk, rows = xfer('both', 'both', size, 61, client_extra=('--rounds', str(rounds)))
        ev = [x for x in rows if x.get('event') == 'both']
        q.check('both-at-once', r.get('ok') is True and r.get('rounds_ok') == rounds and r.get('bytes_rx') == rounds * size and r.get('bytes_tx') == rounds * size and len(ev) == rounds and all(x.get('ok') == 1 for x in ev),
                dict(client=r, peer=ev))
        q.check('both-at-once-counters', counters_ok(d, good, st, 2 * rounds, to_guest=rounds * size, to_server=rounds * size, rin=rounds, rout=rounds), dict(delta=d, stats=st, status=nk, settled=good))

    # the peer pulls 8 KiB per 8 ms: the core's writes into the FreeBSD pipe hit EAGAIN; every byte must still arrive, and later than a fast reader would
    def slow_reader():
        r, d, good, st, nk, rows = xfer('slow', 'ts', RELAY_MIB, 71, peer_extra=('--mode', 'slow'))
        exp = relay_pattern_sha(RELAY_MIB, 71)
        ev = [x for x in rows if x.get('event') == 'ts']
        q.check('slow-reader', r.get('ok') is True and r.get('bytes') == RELAY_MIB and r.get('sha256') == exp and r.get('peer_sha256') == exp and len(ev) == 1 and ev[0].get('ok') == 1 and ev[0].get('ms', 0) >= 700,
                dict(client=r, peer=ev, expected_sha256=exp))
        q.check('slow-reader-counters', counters_ok(d, good, st, 1, to_server=RELAY_MIB, rin=1), dict(delta=d, stats=st, status=nk, settled=good))

    # the peer closes its read end after 64 KiB: the guest writer gets EPIPE (SIGPIPE ignored), the bridge thread does not spin, the connection stays usable
    def reader_closes():
        start_relay_peer(q, 'relay-peer-rclose', '--limit', '65536')
        st0 = S['st']
        pid = spawn('relay-rclose', 'rclose', '--size', str(4 * RELAY_MIB), '--seed', '81', '--hold-ms', '16000')
        ev = wait_event('relay-rclose-event', 'epipe')
        q.check('reader-closes-epipe-event', ev is not None, ev)
        cpu = lkl_cpu_sample(q, 'relay-rclose-cpu')
        q.check('reader-closes-cpu', cpu['total'] <= S['idle']['total'] + 0.5 and all(v['cpu'] <= 0.3 for v in cpu['bridge_threads'].values()), dict(sample=cpu, idle=S['idle'], event=ev))
        r = finish('relay-rclose', pid)
        good, st1, nk = settle('relay-rclose-settle')
        S['st'] = st1
        d = delta(st0, st1)
        rows = relay_peer_rows(q, 'relay-peer-rclose-log')
        closed = [x for x in rows if x.get('event') == 'closed']
        q.check('reader-closes', r.get('ok') is True and r.get('epipe') == 1 and r.get('timed_out') == 0 and 65536 <= r.get('written', 0) < 2 * RELAY_MIB and r.get('peer_closed_at') == 65536 and len(closed) == 1,
                dict(client=r, peer=closed))
        q.check('reader-closes-follow-up', r.get('pong') == 1 and r.get('follow_ok') == 1, dict(client=r, peer=[x for x in rows if x.get('event') == 'ts']))
        q.check('reader-closes-counters', good and st1.get('relays_live') == 0 and d['relays_opened'] == 2 and d['relays_closed'] == 2 and d['relay_bytes_to_server'] >= 65536 + 4096 and d['relay_bytes_to_server'] <= r.get('written', 0) + 4096
                and d['rights_in'] == 2 and d['rights_rejected'] == 0 and d['relays_rejected'] == 0, dict(delta=d, stats=st1, status=nk, settled=good, client=r))

    # the writer (guest) closes after 100 bytes: the peer sees EOF at exactly 100; and the other direction (peer writes 100 and closes: the guest reads 100 then EOF)
    def writer_closes_early():
        r, d, good, st, nk, rows = xfer('early-ts', 'ts', 100, 91)
        exp = relay_pattern_sha(100, 91)
        ev = [x for x in rows if x.get('event') == 'ts']
        q.check('writer-closes-early', r.get('ok') is True and r.get('bytes') == 100 and r.get('peer_read') == 100 and r.get('peer_sha256') == exp and len(ev) == 1 and ev[0].get('eof') == 1 and ev[0].get('read') == 100,
                dict(client=r, peer=ev, expected_sha256=exp))
        q.check('writer-closes-early-counters', counters_ok(d, good, st, 1, to_server=100, rin=1), dict(delta=d, stats=st, status=nk, settled=good))
        r, d, good, st, nk, rows = xfer('early-tg', 'tg', 100, 92)
        exp = relay_pattern_sha(100, 92)
        q.check('writer-closes-early-to-guest', r.get('ok') is True and r.get('bytes') == 100 and r.get('eof') == 1 and r.get('sha256') == exp, dict(client=r, expected_sha256=exp))
        q.check('writer-closes-early-to-guest-counters', counters_ok(d, good, st, 1, to_guest=100, rout=1), dict(delta=d, stats=st, status=nk, settled=good))

    # the parent connection dies mid-transfer (peer SIGKILL): the guest's relay threads exit, nothing hangs, a new peer is served
    def parent_dies_ts():
        start_relay_peer(q, 'relay-peer-pd-ts', '--stall-at', '65536')
        st0 = S['st']
        pid = spawn('relay-pd-ts', 'ts', '--size', str(64 * RELAY_MIB), '--seed', '101', '--tolerate')
        stalled = wait_peer_event('relay-pd-ts-stalled', 'stalled')
        mid = q.bridge('relay-pd-ts-mid', 'stats')
        q.check('parent-dies-ts-live', len(stalled) == 1 and mid.get('relays_live') == 1 and mid.get('conns_live') == 1, dict(peer=stalled, stats=mid))
        q.mgmt('relay-pd-ts-kill', 'pkill -9 bridge_relay_peer; true')
        r = finish('relay-pd-ts', pid)
        good, st1, nk = settle('relay-pd-ts-settle')
        S['st'] = st1
        d = delta(st0, st1)
        q.check('parent-dies-ts', r.get('ok') is True and r.get('timed_out') == 0 and r.get('errno') == 32 and 65536 <= r.get('bytes', 0) < 64 * RELAY_MIB, dict(client=r))
        q.check('parent-dies-ts-released', good and st1.get('relays_live') == 0 and d['relays_opened'] == 1 and d['relays_closed'] == 1 and d['rights_rejected'] == 0, dict(delta=d, stats=st1, status=nk, settled=good))

    def parent_dies_tg():
        start_relay_peer(q, 'relay-peer-pd-tg', '--stall-at', '65536')
        st0 = S['st']
        pid = spawn('relay-pd-tg', 'tg', '--size', str(64 * RELAY_MIB), '--seed', '111', '--tolerate')
        stalled = wait_peer_event('relay-pd-tg-stalled', 'stalled')
        mid = q.bridge('relay-pd-tg-mid', 'stats')
        q.check('parent-dies-tg-live', len(stalled) == 1 and mid.get('relays_live') == 1 and mid.get('conns_live') == 1, dict(peer=stalled, stats=mid))
        q.mgmt('relay-pd-tg-kill', 'pkill -9 bridge_relay_peer; true')
        r = finish('relay-pd-tg', pid)
        good, st1, nk = settle('relay-pd-tg-settle')
        S['st'] = st1
        d = delta(st0, st1)
        q.check('parent-dies-tg', r.get('ok') is True and r.get('timed_out') == 0 and r.get('eof') == 1 and r.get('mismatch_at') == -1 and r.get('bytes', 1 << 40) <= 65536, dict(client=r))
        q.check('parent-dies-tg-released', good and st1.get('relays_live') == 0 and d['relays_opened'] == 1 and d['relays_closed'] == 1 and d['rights_rejected'] == 0, dict(delta=d, stats=st1, status=nk, settled=good))

    def parent_dies_new_peer():
        r, d, good, st, nk, rows = xfer('pd-new', 'ts', RELAY_MIB, 121)
        exp = relay_pattern_sha(RELAY_MIB, 121)
        q.check('parent-dies-new-peer', r.get('ok') is True and r.get('sha256') == exp and r.get('peer_sha256') == exp and r.get('peer_read') == RELAY_MIB, dict(client=r, expected_sha256=exp))
        q.check('parent-dies-new-peer-counters', counters_ok(d, good, st, 1, to_server=RELAY_MIB, rin=1), dict(delta=d, stats=st, status=nk, settled=good))

    # the guest client is SIGKILLed mid-transfer (both directions): the core closes the relays, the peer sees the end of the stream
    def guest_dies_ts():
        start_relay_peer(q, 'relay-peer-gd-ts')
        st0 = S['st']
        pid = spawn('relay-gd-ts', 'ts', '--size', str(1 << 40), '--seed', '131', '--tolerate')
        flowing = wait_bytes('relay-gd-ts-flow', 'relay_bytes_to_server', st0, RELAY_MIB)
        q.check('guest-dies-ts-flowing', flowing is not None, dict(stats=flowing, base=st0))
        q.terminate('relay-gd-ts-kill', pid)
        good, st1, nk = settle('relay-gd-ts-settle')
        S['st'] = st1
        d = delta(st0, st1)
        ev = wait_peer_event('relay-gd-ts-peer', 'ts', 30)
        q.check('guest-dies-ts', len(ev) == 1 and ev[0].get('eof') == 1 and ev[0].get('bad_at') == -1 and ev[0].get('errno') == 0 and ev[0].get('timed_out') == 0 and ev[0].get('read', 0) >= RELAY_MIB, dict(peer=ev))
        q.check('guest-dies-ts-released', good and st1.get('relays_live') == 0 and d['relays_opened'] == 1 and d['relays_closed'] == 1 and d['relay_bytes_to_server'] == (ev[0].get('read') if ev else None) and d['rights_rejected'] == 0,
                dict(delta=d, stats=st1, status=nk, settled=good, peer=ev))

    def guest_dies_tg():
        start_relay_peer(q, 'relay-peer-gd-tg')
        st0 = S['st']
        pid = spawn('relay-gd-tg', 'tg', '--size', str(1 << 40), '--seed', '141', '--tolerate')
        flowing = wait_bytes('relay-gd-tg-flow', 'relay_bytes_to_guest', st0, RELAY_MIB)
        q.check('guest-dies-tg-flowing', flowing is not None, dict(stats=flowing, base=st0))
        q.terminate('relay-gd-tg-kill', pid)
        good, st1, nk = settle('relay-gd-tg-settle')
        S['st'] = st1
        d = delta(st0, st1)
        ev = wait_peer_event('relay-gd-tg-peer', 'tg', 30)
        q.check('guest-dies-tg', len(ev) == 1 and ev[0].get('errno') != 0 and ev[0].get('timed_out') == 0 and ev[0].get('written', 0) >= RELAY_MIB, dict(peer=ev))
        q.check('guest-dies-tg-released', good and st1.get('relays_live') == 0 and d['relays_opened'] == 1 and d['relays_closed'] == 1 and d['rights_rejected'] == 0, dict(delta=d, stats=st1, status=nk, settled=good, peer=ev))

    # nine pipes in one message: the per-connection limit (8) resets the connection, counted; a new connection works
    def nine_pipes():
        start_relay_peer(q, 'relay-peer-nine', '--mode', 'nine')
        st0 = S['st']
        r = client('relay-nine', 'nine')
        good, st1, nk = settle('relay-nine-settle')
        S['st'] = st1
        d = delta(st0, st1)
        S['rej'] += d['rights_rejected']
        shape = [x for x in relay_peer_rows(q, 'relay-peer-nine-log') if x.get('event') == 'shape']
        r2, d2, good2, st2, nk2, rows2 = xfer('nine-after', 'tg', 65536, 151)      # the recovery run goes first: a failed counter check must not hide it
        exp = relay_pattern_sha(65536, 151)
        q.check('nine-pipes', r.get('ok') is True and r.get('reset') == 1 and len(shape) == 1 and shape[0].get('end') in ('eof', 'reset'), dict(client=r, peer=shape))
        # the 9th pipe is refused by the guest at RELAY_OPEN (limit 8 per connection) before any right reaches the core: reset + relays_rejected + 1, rights_rejected is NOT counted there (by design)
        q.check('nine-pipes-counters', good and st1.get('relays_live') == 0 and d['relays_rejected'] == 1 and d['relays_opened'] == d['relays_closed'] and d['relays_opened'] <= 8,
                dict(delta=d, stats=st1, status=nk, settled=good))
        q.check('nine-pipes-recovers', r2.get('ok') is True and r2.get('sha256') == exp and counters_ok(d2, good2, st2, 1, to_guest=65536, rout=1), dict(client=r2, delta=d2, stats=st2, expected_sha256=exp))

    # descriptor shapes the server may not send: a socket, a regular file with content: each resets the connection, counted, no relay opened
    def bad_shape(kind):
        start_relay_peer(q, f'relay-peer-bad-{kind}', '--mode', f'bad-{kind}')
        st0 = S['st']
        r = client(f'relay-bad-{kind}', 'bad')
        good, st1, nk = settle(f'relay-bad-{kind}-settle')
        S['st'] = st1
        d = delta(st0, st1)
        S['rej'] += d['rights_rejected']
        shape = [x for x in relay_peer_rows(q, f'relay-peer-bad-{kind}-log') if x.get('event') == 'shape']
        ok = r.get('ok') is True and r.get('reset') == 1 and r.get('got_fd') == 0 and len(shape) == 1 and shape[0].get('sent') == 1 and shape[0].get('end') in ('eof', 'reset') \
            and good and st1.get('relays_live') == 0 and d['rights_rejected'] == 1 and d['relays_opened'] == 0 and d['relays_closed'] == 0
        return ok, dict(client=r, peer=shape, delta=d, stats=st1, status=nk, settled=good)

    def bad_socket():
        ok, det = bad_shape('socket')
        q.check('bad-shape-socket', ok, det)

    # a NAMED FIFO's write end sent by the server is a pipe like any other (the translation plan says pipe/FIFO): relayed byte-exact, guest -> server
    def fifo_relayed():
        size = RELAY_MIB
        r, d, good, st, nk, rows = xfer('fifo', 'ts', size, 161, peer_extra=('--mode', 'fifo'))
        exp = relay_pattern_sha(size, 161)
        ev = [x for x in rows if x.get('event') == 'ts']
        q.check('fifo-relayed', r.get('ok') is True and r.get('bytes') == size and r.get('sha256') == exp and r.get('peer_sha256') == exp and r.get('peer_read') == size and len(ev) == 1 and ev[0].get('ok') == 1
                and ev[0].get('eof') == 1 and ev[0].get('sha256') == exp, dict(client=r, peer=ev, expected_sha256=exp))
        q.check('fifo-relayed-counters', counters_ok(d, good, st, 1, to_server=size, rin=1), dict(delta=d, stats=st, status=nk, settled=good))

    def bad_file():
        ok, det = bad_shape('file')
        q.check('bad-shape-file', ok, det)

    # informational, not asserted: a pipe READ end from the server (FreeBSD pipes are bidirectional descriptors: the write probe may not tell the ends apart)
    def bad_piperd():
        ok, det = bad_shape('piperd')
        det['met_reset_expectation'] = ok
        q.emit(dict(kind='info', step='bad-shape-piperd-info', details=det))

    for name, fn in (('relay-to-guest-exact', to_guest_exact), ('relay-to-guest-big', to_guest_big), ('relay-to-server-exact', to_server_exact), ('relay-to-server-big', to_server_big),
                     ('relay-guest-read-end', guest_read_end), ('relay-both-at-once', both_at_once), ('relay-slow-reader', slow_reader), ('relay-reader-closes', reader_closes),
                     ('relay-writer-closes-early', writer_closes_early), ('relay-parent-dies-ts', parent_dies_ts), ('relay-parent-dies-tg', parent_dies_tg), ('relay-parent-dies-new-peer', parent_dies_new_peer),
                     ('relay-guest-dies-ts', guest_dies_ts), ('relay-guest-dies-tg', guest_dies_tg), ('relay-nine-pipes', nine_pipes),
                     ('relay-fifo', fifo_relayed), ('relay-bad-socket', bad_socket), ('relay-bad-file', bad_file), ('relay-bad-piperd', bad_piperd)):
        q.gate(name, fn)

    # ---- end state: leaks ----
    q.mgmt('relay-peer-stop', f'pkill -9 bridge_relay_peer; rm -f {SERVER_DIR}/{RELAY_NAME}; true')
    time.sleep(3.0)
    good, st, nk = settle('relay-end-settle')
    thread_dump('relay-threads-end')
    q.check('relay-end-counters', good and st.get('relays_opened') == st.get('relays_closed') and st.get('relays_live') == 0 and st.get('conns_live') == 0 and st.get('upcalls_armed') == ub.get('upcalls_armed')
            and st.get('rights_rejected') == ub.get('rights_rejected', 0) + S['rej'], dict(stats=st, baseline=ub, expected_rejected=ub.get('rights_rejected', 0) + S['rej'], settled=good))
    q.check('end-window-slots', st.get('window_slots') == 0 and st.get('window_objs') == 0 and st.get('window_bytes') == 0, st)
    end = q.status('end-state')
    q.check('end-kthreads-baseline', end['nkthread'] <= base['nkthread'] + 2, dict(base=base, end=end))
    q.check('end-upcalls-zero', end['nupcall'] == base['nupcall'], dict(base=base, end=end))
    q.check('end-wired-unchanged', end['mem_wired_bytes'] == base['mem_wired_bytes'], dict(base=base, end=end))
    q.check('end-kproc-fds', q.kproc_fds('end-fds') <= base_fds + 1, dict(base=base_fds))
    cpu = lkl_cpu_sample(q, 'relay-end-cpu')
    q.check('end-cpu-idle', cpu['total'] <= S['idle']['total'] + 0.5 and all(v['cpu'] <= 0.3 for v in cpu['bridge_threads'].values()), dict(sample=cpu, idle=S['idle']))


POOL_PEER = '/tmp/bridge_pool_peer'
POOL_NAME = 'pool-0'
POOL_GUEST = '/run/lkl-bridge/pool-0'
FP_KEYS = ('pool_opened', 'pool_released', 'pool_refused', 'pool_bytes_copied', 'pool_syncs', 'pool_syncs_skipped', 'rights_in', 'rights_out', 'rights_rejected', 'window_objs', 'window_slots', 'opened', 'closed')
FP_TMPFS_MAGIC = 0x01021994
FP_VARIANTS = (('tmp', '/tmp', ()), ('shm', '/mnt/lklshm', ('--tmpfs',)), ('disk', '/mnt/lklpool', ()))   # the guest's /tmp, a tmpfs of its own (64 MiB, mounted by the client: /dev/shm is too small), the ext4 scratch disk
FP_REFUSALS = (('big', 0), ('dev', 0), ('fifo', 0), ('proc', 0), ('wronly', 0), ('count', 32), ('total', 2))   # kind, pools that pass before the connection is reset
FP_MEMFDS = ('exec', 'exec-sealed', 'exec-wseal', 'exec-grow', 'noexec')

# Every q.check() name of filepool_gate, in execution order (see RELAY_STEPS).
FILEPOOL_STEPS = [
    'filepool-endpoint-added', 'filepool-initial', 'filepool-commit-order', 'filepool-grow', 'filepool-dedupe', 'filepool-release', 'filepool-memfd',
    'filepool-refusals', 'filepool-hot-kill', 'filepool-no-memfd-refused', 'filepool-counters', 'filepool-end']


def start_pool_peer(q, step, name=POOL_NAME):
    q.mgmt(step, f'pkill -9 bridge_pool_peer; rm -f {SERVER_DIR}/{name}; nohup {POOL_PEER} {SERVER_DIR} {name} </dev/null >/tmp/bridge_pool_peer.log 2>&1 & '
                 f'echo $! > /tmp/bridge_pool_peer.pid; sleep 0.4; test -S {SERVER_DIR}/{name}')


def pool_peer_rows(q, step):
    return parse_rows(q.mgmt(step, 'cat /tmp/bridge_pool_peer.log'), 'bridge_pool_peer')


def filepool_gate(q):
    """Regular files as wl_shm pools (what stock Wine's wayland driver sends: an unlinked file it mmaps and keeps writing): the bridge hands the FreeBSD server a shadow
    shared-memory object and refreshes it from the file before every later message.  The client (fixtures/bridge_pool_client.c, in the guest) and the peer
    (fixtures/bridge_pool_peer.c, a FreeBSD process that maps the object read-only) check the content at every step: the initial copy, a store through the writable mapping that no
    message announced (commit order), a pwrite into a file nobody mapped, growth with ftruncate + mremap, the same file sent twice (one pool), release after munmap + close.  Run
    on /tmp, on a tmpfs and on the ext4 scratch disk.  Then the refusals (a file over 256 MiB, a device, a FIFO, a /proc file, a write-only file, the 33rd pool, the total over
    512 MiB: each resets the connection, counted, and the next connection works), the peer killed mid-run, an endpoint that does not share memfds, and the usual leak baselines."""
    base = q.status('baseline')
    base_fds = q.kproc_fds('baseline-fds')
    add = q.bridge('add-pool', 'add', '--dir', SERVER_DIR, '--name', POOL_NAME, '--guest', POOL_GUEST, '--mode', '0666', '--max-conn', '8')
    q.check('filepool-endpoint-added', add.get('eps_live') == 1, add)
    time.sleep(2.0)
    ub = q.bridge('pool-baseline-stats', 'stats')
    S = dict(n=0, st=ub, runs={}, events={}, endpoint=add.get('id'))

    def uniq(step):
        S['n'] += 1
        return f'{step}-{S["n"]}'

    def spawn(step, *args):
        return q.spawn(step, q.fixture_dir_linux + '/bridge_pool_client-linux', POOL_GUEST, *args, console=True)

    def finish(step, pid):
        q.wait(step, pid, expected_status=None)
        return q.collect(step, 1, fixture='bridge_pool_client')[0]

    def client(step, *args):
        return finish(step, spawn(step, *args))

    def delta(st0, st1):
        return {k: st1.get(k, 0) - st0.get(k, 0) for k in FP_KEYS}

    def live(st):
        return st.get('pool_opened', 0) - st.get('pool_released', 0)

    def settle(step, timeout=60):
        """Poll until no connection, no pool, upcalls and kernel threads back to baseline (or the deadline): (settled, stats, status)."""
        deadline = time.monotonic() + timeout
        while True:
            st = q.bridge(uniq(step), 'stats')
            nk = q.status(uniq(step + '-status'))
            good = st.get('conns_live') == 0 and live(st) == 0 and st.get('upcalls_armed') == ub.get('upcalls_armed') and nk['nkthread'] <= base['nkthread'] + 2
            if good or time.monotonic() >= deadline:
                return good, st, nk
            time.sleep(1.0)

    def wait_event(step, name, timeout=120):
        """The next event row `name` of a guest client (printed while it runs; events seen before are not counted again): the row, or None."""
        deadline = time.monotonic() + timeout
        while True:
            rows = [r for r in parse_rows(q.logs(uniq(step)), 'bridge_pool_event') if r.get('event') == name]
            if len(rows) > S['events'].get(name, 0):
                S['events'][name] = len(rows)
                return rows[-1]
            if time.monotonic() >= deadline:
                return None
            time.sleep(0.5)

    def wait_stats(step, predicate, timeout):
        """Stats until predicate(stats) or the deadline: (predicate held, last stats)."""
        deadline = time.monotonic() + timeout
        while True:
            st = q.bridge(uniq(step), 'stats')
            if predicate(st):
                return True, st
            if time.monotonic() >= deadline:
                return False, st
            time.sleep(1.0)

    def peer_ok(run, pools):
        served = [x for x in run['peer'] if x.get('event') == 'served']
        return len(served) == 1 and served[0].get('bad') == 0 and served[0].get('end') == 'quit' and served[0].get('pools') == pools

    def main_run(tag, directory, extra, hold_ms=0, sample=False):
        """One `main` client against a fresh peer; with `sample` the bridge counters are read while the client holds still at its 'dedupe' and 'released' events."""
        start_pool_peer(q, f'pool-peer-{tag}')
        st0 = S['st']
        pid = spawn(f'pool-{tag}', 'main', '--dir', directory, '--hold-ms', str(hold_ms), *extra)
        samples = {}
        if sample:
            samples['dedupe_event'] = wait_event(f'pool-{tag}-ev-dedupe', 'dedupe')
            samples['dedupe'] = q.bridge(uniq(f'pool-{tag}-at-dedupe'), 'stats')
            samples['released_event'] = wait_event(f'pool-{tag}-ev-released', 'released')
            samples['released_ok'], samples['released'] = wait_stats(f'pool-{tag}-at-released', lambda st: st.get('pool_released', 0) - st0.get('pool_released', 0) == 1
                                                                      and st.get('window_objs', 0) - st0.get('window_objs', 0) == 1, max(5, hold_ms / 1000 - 5))
        r = finish(f'pool-{tag}', pid)
        good, st1, nk = settle(f'pool-{tag}-settle')
        S['st'] = st1
        return dict(tag=tag, client=r, delta=delta(st0, st1), settled=good, stats=st1, status=nk, peer=pool_peer_rows(q, f'pool-peer-{tag}-log'), samples=samples, st0=st0)

    def variants():
        for tag, directory, extra in FP_VARIANTS:
            S['runs'][tag] = main_run(tag, directory, extra, hold_ms=20000 if tag == 'tmp' else 0, sample=tag == 'tmp')

    q.gate('filepool-variants', variants)

    def each(field):
        return all(S['runs'][tag]['client'].get(field) == 1 for tag, _, _ in FP_VARIANTS)

    def initial():
        info = {tag: dict(fstype=S['runs'][tag]['client'].get('fstype'), initial=S['runs'][tag]['client'].get('initial'), initial2=S['runs'][tag]['client'].get('initial2'), peer=S['runs'][tag]['peer'],
                          error=S['runs'][tag]['client'].get('error')) for tag, _, _ in FP_VARIANTS}
        q.emit(dict(kind='info', step='filepool-fstypes', details={tag: v['fstype'] for tag, v in info.items()}))
        shm_fs = int(S['runs']['shm']['client'].get('fstype', '0x0'), 16)
        q.check('filepool-initial', each('initial') and each('initial2') and shm_fs == FP_TMPFS_MAGIC and all(peer_ok(S['runs'][tag], 3) for tag, _, _ in FP_VARIANTS), info)

    q.gate('filepool-initial-row', initial)

    def commit_order():
        q.check('filepool-commit-order', each('chk_a') and each('chk_p') and each('commit_mmap') and each('edges') and each('commit_pwrite') and each('pwrite_edges'),
                {tag: {k: S['runs'][tag]['client'].get(k) for k in ('chk_a', 'chk_p', 'commit_mmap', 'edges', 'commit_pwrite', 'pwrite_edges')} for tag, _, _ in FP_VARIANTS})

    q.gate('filepool-commit-order-row', commit_order)

    def grow():
        q.check('filepool-grow', each('grow') and each('grow_keeps') and all(S['runs'][tag]['client'].get('grow_st', 0) > S['runs'][tag]['client'].get('initial_st', 1 << 62) for tag, _, _ in FP_VARIANTS),
                {tag: {k: S['runs'][tag]['client'].get(k) for k in ('grow', 'grow_st', 'initial_st', 'grow_keeps')} for tag, _, _ in FP_VARIANTS})

    q.gate('filepool-grow-row', grow)

    def dedupe():
        run = S['runs']['tmp']
        d = delta(run['st0'], run['samples']['dedupe'])
        # three descriptors were sent (pool 0, pool 1, pool 0 again) but only two pools and two shadow objects exist; the peer says the second descriptor of the file is the object of slot 0 when it can tell
        q.check('filepool-dedupe', run['client'].get('dedupe_ok') == 1 and d['pool_opened'] == 2 and d['pool_released'] == 0 and d['window_objs'] == 2 and d['rights_out'] == 3
                and run['client'].get('dedupe_same') in (0, 1), dict(client=run['client'], delta_at_dedupe=d, samples=run['samples']))

    q.gate('filepool-dedupe-row', dedupe)

    def release():
        run = S['runs']['tmp']
        at_dedupe, at_release = run['samples']['dedupe'], run['samples']['released']
        d = delta(run['st0'], at_release)
        q.check('filepool-release', run['client'].get('closed_ok') == 1 and run['samples'].get('released_ok') is True and d['pool_opened'] == 2 and d['pool_released'] == 1 and d['window_objs'] == 1
                and at_release.get('window_slots', 0) <= at_dedupe.get('window_slots', 0) - 60 and run['delta']['pool_released'] == 2 and run['settled'] and run['stats'].get('window_objs') == ub.get('window_objs'),
                dict(delta_at_release=d, slots_at_dedupe=at_dedupe.get('window_slots'), slots_at_release=at_release.get('window_slots'), run=run['delta'], settled=run['settled'], stats=run['stats']))

    q.gate('filepool-release-row', release)

    # ---- Linux memfds as pools (MFD_EXEC memfds stay ordinary files in the guest: sealed, grown, written then unmapped): the server gets a non-executable shadow; a MFD_NOEXEC_SEAL memfd is a shared-memory object already ----
    def memfd_pools():
        start_pool_peer(q, 'pool-peer-memfd')
        results = []
        for variant in FP_MEMFDS:
            st0 = S['st']
            pid = spawn(f'pool-memfd-{variant}', 'memfd', variant, '--hold-ms', '12000')
            ev = wait_event(f'pool-memfd-{variant}-ev', 'memfd_held', 90)
            at = q.bridge(uniq(f'pool-memfd-{variant}-at'), 'stats')
            r = finish(f'pool-memfd-{variant}', pid)
            good, st1, nk = settle(f'pool-memfd-{variant}-settle')
            S['st'] = st1
            d, da = delta(st0, st1), delta(st0, at)
            pooled = 0 if variant == 'noexec' else 1
            ok = ev is not None and good and r.get('ok') is True and da['pool_opened'] == pooled and da['window_objs'] == 1 and d['pool_opened'] == pooled and d['pool_released'] == pooled \
                and d['pool_refused'] == 0 and d['rights_rejected'] == 0 and d['window_objs'] == 0 and r.get('seal_ok') != 0
            results.append(dict(variant=variant, ok=ok, client=r, delta=d, delta_at_hold=da, settled=good))
        served = [x for x in pool_peer_rows(q, 'pool-peer-memfd-log') if x.get('event') == 'served']
        q.emit(dict(kind='info', step='filepool-memfd-exec-probe', details={x['variant']: x['client'].get('exec_errno') for x in results}))   # the server's PROT_EXEC mmap of each object: reported, not judged
        q.check('filepool-memfd', all(x['ok'] for x in results) and len(served) == len(FP_MEMFDS) and all(x.get('bad') == 0 and x.get('end') == 'quit' for x in served), dict(results=results, peer=served))

    q.gate('filepool-memfd-row', memfd_pools)

    # ---- refusals: each resets only its own connection; the next one works ----
    def refusals():
        start_pool_peer(q, 'pool-peer-refuse')
        results = []
        for kind, pooled in FP_REFUSALS:
            st0 = S['st']
            r = client(f'pool-refuse-{kind}', 'refuse', kind)
            good, st1, nk = settle(f'pool-refuse-{kind}-settle')
            S['st'] = st1
            d = delta(st0, st1)
            ok = good and r.get('ok') is True and r.get('reset') == 1 and r.get('pooled') == pooled and r.get('next_ok') == 1 and d['pool_refused'] == 1 and d['rights_rejected'] == 1 \
                and d['pool_opened'] == pooled + 1 and d['pool_released'] == pooled + 1 and st1.get('window_objs') == ub.get('window_objs')
            results.append(dict(kind=kind, ok=ok, client=r, delta=d, settled=good))
        q.check('filepool-refusals', all(x['ok'] for x in results), results)

    q.gate('filepool-refusals-row', refusals)

    # ---- the peer is killed while the client is writing and sending: ECONNRESET / EPIPE, nothing leaks, a new connection works ----
    def hot_kill():
        start_pool_peer(q, 'pool-peer-hot')
        st0 = S['st']
        pid = spawn('pool-hot', 'hot', '--idle-ms', '60000')
        ready = wait_event('pool-hot-ev', 'hot_ready', 90)
        mid = q.bridge(uniq('pool-hot-mid'), 'stats')
        q.mgmt('pool-hot-kill', 'pkill -9 bridge_pool_peer; true')
        r = finish('pool-hot', pid)
        good, st1, nk = settle('pool-hot-settle')
        S['st'] = st1
        d = delta(st0, st1)
        start_pool_peer(q, 'pool-peer-reconnect')
        r2 = client('pool-reconnect', 'basic')
        good2, st2, nk2 = settle('pool-reconnect-settle')
        S['st'] = st2
        q.check('filepool-hot-kill', ready is not None and mid.get('conns_live') == 1 and live(mid) - live(st0) == 1 and r.get('broke') == 1 and r.get('rounds', 0) > 0 and good and d['pool_opened'] == 1 and d['pool_released'] == 1
                and d['rights_rejected'] == 0 and st1.get('window_objs') == ub.get('window_objs') and r2.get('good') == 1 and good2,
                dict(client=r, mid=mid, delta=d, settled=good, reconnect=r2, settled2=good2, stats=st2))

    q.gate('filepool-hot-kill-row', hot_kill)

    # ---- an endpoint that opted out of memfd sharing cannot make shadow objects: the pool is refused like any other descriptor ----
    def no_memfd():
        q.bridge('pool-remove-ep', 'remove', '--id', str(S['endpoint']))
        off = q.bridge('pool-add-no-memfd', 'add', '--dir', SERVER_DIR, '--name', POOL_NAME, '--guest', POOL_GUEST, '--mode', '0666', '--max-conn', '8', '--no-memfd-shm')
        S['endpoint'] = off.get('id')
        time.sleep(2.0)
        start_pool_peer(q, 'pool-peer-no-memfd')
        st0 = S['st']
        r = client('pool-no-memfd', 'basic')
        good, st1, nk = settle('pool-no-memfd-settle')
        S['st'] = st1
        d = delta(st0, st1)
        q.check('filepool-no-memfd-refused', off.get('eps_live') == 1 and r.get('connected') == 1 and r.get('good') == 0 and good and d['pool_refused'] == 1 and d['rights_rejected'] == 1 and d['pool_opened'] == 0
                and d['window_objs'] == 0, dict(client=r, delta=d, settled=good, endpoint=off))

    q.gate('filepool-no-memfd-row', no_memfd)

    # ---- the books ----
    def counters():
        st = S['st']
        d = delta(ub, st)
        mains = {}
        for tag, _, _ in FP_VARIANTS:
            c, rd = S['runs'][tag]['client'], S['runs'][tag]['delta']
            want = c['size'] + c['size2'] + c['len_b'] + c['len_q'] + c['grow_len']     # initial copies, the two rewritten regions, the grown tail: pages that differ, never the whole file again
            mains[tag] = dict(bytes=rd['pool_bytes_copied'], want=want, syncs=rd['pool_syncs'], skipped=rd['pool_syncs_skipped'], opened=rd['pool_opened'], released=rd['pool_released'], refused=rd['pool_refused'])
        tmpfs = lambda tag: int(S['runs'][tag]['client'].get('fstype', '0x0'), 16) == FP_TMPFS_MAGIC     # shmem does not stamp mmap stores: never skipped; a file system that does is
        mains_ok = all(m['want'] <= m['bytes'] <= m['want'] + 65536 and m['syncs'] >= 10 and (m['skipped'] == 0 if tmpfs(tag) else m['skipped'] >= 1) and m['opened'] == 2 and m['released'] == 2 and m['refused'] == 0 for tag, m in mains.items())
        q.check('filepool-counters', mains_ok and live(st) == 0 and d['pool_opened'] == d['pool_released'] and d['pool_refused'] == len(FP_REFUSALS) + 1 and d['rights_rejected'] == len(FP_REFUSALS) + 1
                and d['pool_syncs'] > 0 and d['pool_syncs_skipped'] > 0 and d['pool_bytes_copied'] > 0 and d['rights_in'] == 0, dict(total=d, mains=mains, stats=st))

    q.gate('filepool-counters-row', counters)

    # ---- end state: leaks ----
    q.mgmt('pool-peer-stop', f'pkill -9 bridge_pool_peer; rm -f {SERVER_DIR}/{POOL_NAME}; true')
    time.sleep(3.0)
    good, st, nk = settle('pool-end-settle')
    end = q.status('end-state')
    fds = q.kproc_fds('end-fds')
    q.check('filepool-end', good and st.get('window_slots') == 0 and st.get('window_objs') == 0 and st.get('window_bytes') == 0 and st.get('conns_live') == 0 and live(st) == 0
            and st.get('upcalls_armed') == ub.get('upcalls_armed') and end['nkthread'] <= base['nkthread'] + 2 and end['nupcall'] == base['nupcall'] and end['mem_wired_bytes'] == base['mem_wired_bytes']
            and fds <= base_fds + 1, dict(stats=st, baseline=ub, base=base, end=end, kproc_fds=fds, base_fds=base_fds, settled=good))


PLAN = {'relay': dict(funcs=('relay_gate',), steps=RELAY_STEPS), 'filepool': dict(funcs=('filepool_gate',), steps=FILEPOOL_STEPS)}


def planned_steps():
    """Names of the literal q.check('...') calls in the gate functions, per gate."""
    tree = ast.parse(Path(__file__).read_text())
    funcs = {n.name: n for n in tree.body if isinstance(n, ast.FunctionDef)}
    found = {}
    for gate, plan in PLAN.items():
        names = set()
        for fname in plan['funcs']:
            for node in ast.walk(funcs[fname]):
                if isinstance(node, ast.Call) and isinstance(node.func, ast.Attribute) and node.func.attr == 'check' and node.args \
                        and isinstance(node.args[0], ast.Constant) and isinstance(node.args[0].value, str):
                    names.add(node.args[0].value)
        found[gate] = names
    return found


def selfcheck():
    found = planned_steps()
    report = {}
    ok = True
    for gate, plan in PLAN.items():
        planned, seen = set(plan['steps']), found[gate]
        report[gate] = dict(planned=len(planned), asserted=len(seen), planned_not_asserted=sorted(planned - seen), asserted_not_planned=sorted(seen - planned), duplicates=len(plan['steps']) - len(planned))
        ok = ok and planned == seen and len(plan['steps']) == len(planned)
    print(json.dumps(dict(kind='selfcheck', ok=ok, gates=report), indent=1, sort_keys=True))
    return 0 if ok else 1


def main():
    gates = ('bridge', 'wayland', 'shm', 'memfd', 'memfdshort', 'wlshm', 'relay', 'filepool')
    if len(sys.argv) >= 2 and sys.argv[1] == 'selfcheck':
        return selfcheck()
    if len(sys.argv) < 2 or sys.argv[1] not in gates:
        sys.exit('usage: core-bridge.py {bridge|wayland|shm|memfd|memfdshort|wlshm|relay|filepool|selfcheck} [harness options: --slot N --tier 11|11.0|14 --blob ... --output ...]')
    gate = sys.argv.pop(1)
    options = sys.argv[1:]
    if '--output' not in options:
        sys.argv.extend(['--output', str(ROOT / f'artifacts/core-bridge-{gate}.jsonl')])
    if '--ram-mib' not in options:
        sys.argv.extend(['--ram-mib', '512'])
    if gate == 'memfdshort':            # one LKL CPU: a waiter that kept it would stop every other thread; the knobs model the host's page shortage
        sys.argv.extend(['--ncpus', '1', '--cmdline', 'loglevel=7 win_short_ms=3000 win_short_off_kib=4096'])
    q = Bridge('bridge')
    q.up_args = ()
    q.planned = (['shm-endpoint-added', 'shm-rw', 'shm-big', 'shm-ro', 'shm-revoke-sigbus', 'shm-null-inert', 'shm-null-counters', 'shm-end-no-slots', 'end-kthreads-baseline', 'end-upcalls-zero', 'end-kproc-fds'] if gate == 'shm' else ['wlshm-endpoint-added', 'wlshm-control', 'wlshm-guest-client', 'wlshm-guest-pixels-1', 'wlshm-guest-pixels-2', 'wlshm-plain-pooled', 'wlshm-plain-pixels-1', 'wlshm-plain-pixels-2', 'wlshm-plain-counters', 'wlshm-end-clean', 'end-kthreads-baseline', 'end-upcalls-zero', 'end-kproc-fds'] if gate == 'wlshm' else ['memfdshort-endpoint-added', 'memfdshort-waited', 'memfdshort-cpu-free', 'memfdshort-released'] if gate == 'memfdshort' else ['memfd-endpoint-added', 'memfd-local', 'memfd-heavy-unwired', 'memfd-fill', 'memfd-cross', 'memfd-survive', 'memfd-grow', 'memfd-sparse', 'memfd-sparse-wired', 'memfd-exec-pooled', 'memfd-exec-closed', 'memfd-private-pooled', 'memfd-private-closed', 'memfd-cycles-released', 'memfd-wire-balance', 'memfd-wire-balance-slots', 'memfd-kernel-copy', 'memfd-kernel-copy-released', 'memfd-off-local', 'end-kthreads-baseline', 'end-upcalls-zero', 'end-kproc-fds'] if gate == 'memfd' else ['wayland-endpoint-added', 'control-probe-ok', 'guest-probe-ok', 'globals-identical-to-native', 'hotplug-no-live-conns', 'end-kthreads-baseline', 'end-upcalls-zero', 'end-kproc-fds'] if gate == 'wayland' else ['endpoint-added', 'control-echo-ok', 'absent-reset-econnreset', 'echo-1m', 'echo-64m', 'churn-counts', 'cap-8', 'midstream-reset',
                 'endpoint-removed', 're-added-echo', 'chaos-no-live-conns', 'end-kthreads-baseline', 'end-upcalls-zero', 'end-kproc-fds', 'teardown-live-conn'])
    if gate == 'relay':
        q.planned = list(RELAY_STEPS)
    if gate == 'filepool':
        q.planned = list(FILEPOOL_STEPS)
    return q.execute({'bridge': bridge_gate, 'wayland': wayland_gate, 'shm': shm_gate, 'memfd': memfd_gate, 'memfdshort': memfdshort_gate, 'wlshm': wlshm_gate, 'relay': relay_gate, 'filepool': filepool_gate}[gate])


if __name__ == '__main__':
    sys.exit(main())
