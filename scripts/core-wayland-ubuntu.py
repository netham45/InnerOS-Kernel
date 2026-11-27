#!/usr/bin/env python3
"""Real-client acceptance of the socket bridge: a STOCK Ubuntu (PID 1 under the core) runs unchanged Wayland clients (distribution packages) against the
FreeBSD sway compositor through the bridge.  Their wl_shm pools are guest memfds (FreeBSD shared-memory objects), so the compositor renders the clients' own pixels.

    core-wayland-ubuntu.py [harness options: --slot N --tier 14 --blob ... --output ...]

The guest is booted exactly like core-k5.py network-package; this gate then installs `weston` from the Ubuntu archive (guest apt over the core's network),
starts sway on the FreeBSD side, adds the bridge endpoint, runs weston-simple-shm in the guest and takes screenshots with grim (a FreeBSD tool).
"""
import importlib.util
import json
import os
import shlex
import subprocess
import sys
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent


def load(name, filename):
    spec = importlib.util.spec_from_file_location(name, HERE / filename)
    module = importlib.util.module_from_spec(spec)
    sys.modules[name] = module
    spec.loader.exec_module(module)
    return module


k5 = load('core_k5_for_ubuntu', 'core-k5.py')
cb = load('core_bridge_for_ubuntu', 'core-bridge.py')
common = k5.common
GUEST_USER = os.environ.get('LKL_SSH_USER', 'ubuntu')


class UbuntuWayland(k5.NetworkQualification):
    # core-k5.py and core-bridge.py each load their own copy of the common harness module, so the two Qualification classes are unrelated: borrow the bridge
    # helpers as plain functions instead of inheriting from both.
    mgmt = cb.Bridge.mgmt
    bridge = cb.Bridge.bridge
    status = cb.Bridge.status
    kproc_fds = cb.Bridge.kproc_fds
    native_server_dir_setup = cb.Bridge.native_server_dir_setup

    def setup(self):
        k5.NetworkQualification.setup(self)
        self.invoke('sync-bridge-fixtures', 'sync', 'fixtures/bridge_peer.c', 'fixtures/bridge_client.c', 'fixtures/wayland_probe.c', 'fixtures/wayland_shm_client.c',
                    'fixtures/ppm_count.c')
        self.run('build-bridge-native', f'cd {common.GUEST}/fixtures && cc -O2 -o {cb.WPROBE_NATIVE} wayland_probe.c && cc -O2 -o {cb.PPM_COUNT} ppm_count.c', 120, setup_transport=True)
        if not getattr(self, 'keep_server_dir', False):
            self.run('server-dir', f'pkill -9 -x sway; rm -rf {cb.SERVER_DIR} && mkdir -p {cb.SERVER_DIR} && chmod 755 {cb.SERVER_DIR}', required=False)
        self.seen = {}

    def gssh(self, step, remote, limit=300, required=True):
        """A command in the guest over ssh (through the jump host and the core's port forward)."""
        key = k5.ssh_key()
        command = ['ssh', '-T', '-J', self.args.host, '-p', str(self.extra['ssh_port']), '-i', str(key), '-o', 'BatchMode=yes', '-o', 'IdentitiesOnly=yes',
                   '-o', 'StrictHostKeyChecking=no', '-o', 'UserKnownHostsFile=/dev/null', '-o', 'ConnectTimeout=20', GUEST_USER + '@127.0.0.1', remote]
        started = time.monotonic()
        try:
            result = subprocess.run(command, capture_output=True, text=True, timeout=limit)
            status, out, err, timed = result.returncode, result.stdout, result.stderr, False
        except subprocess.TimeoutExpired as error:
            status, out, err, timed = None, str(error.stdout or ''), str(error.stderr or ''), True
        self.emit(dict(kind='command', step=step, command=['gssh', remote], exit_status=status, timed_out=timed, stdout=out[-6000:], stderr=err[-1500:],
                       elapsed_seconds=time.monotonic() - started))
        if required and (status != 0 or timed):
            raise common.Failure(f'{step}: exit {status} timed_out {timed}: {(out + err)[-1200:]}')
        return out

    def wait_ssh(self, limit=600):
        end = time.monotonic() + limit
        while time.monotonic() < end:
            try:
                self.gssh('ssh-ready', 'true', 30)
                return
            except common.Failure:
                time.sleep(5)
        raise common.Failure('ssh-ready: the guest never answered')


def ubuntu_gate(q):
    q.wait_ssh()
    base = q.status('baseline')
    q.native_server_dir_setup()
    q.run('install-sway-grim', 'env ASSUME_ALWAYS_YES=yes pkg install -y sway grim', 900)
    add = q.bridge('add-wayland', 'add', '--dir', cb.SERVER_DIR, '--name', 'wayland-0', '--guest', '/run/lkl-bridge/wayland-0', '--mode', '0666', '--max-conn', '16')
    q.check('ubuntu-endpoint-added', add.get('eps_live') == 1, add)
    time.sleep(2.0)
    q.gssh('guest-listener', 'ls -l /run/lkl-bridge/wayland-0 && stat -c %F /run/lkl-bridge/wayland-0')
    q.gssh('apt-update', 'sudo -n apt-get -o APT::Update::Error-Mode=any update', 600)
    q.gssh('install-weston', 'sudo -n env DEBIAN_FRONTEND=noninteractive apt-get install -y weston && command -v weston-simple-shm', 1500)
    cb.start_sway(q, 'sway-start')

    def shot(step, extra=''):
        out = q.mgmt(step, f'rm -f /tmp/shot.ppm; su -m {cb.SWAY_USER} -c "env XDG_RUNTIME_DIR={cb.SERVER_DIR} WAYLAND_DISPLAY=wayland-0 /usr/local/bin/grim -t ppm /tmp/shot.ppm" '
                           f'&& {cb.PPM_COUNT} /tmp/shot.ppm --stats', 60)
        rows = [json.loads(x) for x in out.splitlines() if x.startswith('{')]
        return rows[-1] if rows else None

    empty = shot('shot-empty')
    q.check('ubuntu-empty-screen', empty is not None and empty['other'] == 0, empty)
    env = 'XDG_RUNTIME_DIR=/tmp WAYLAND_DISPLAY=/run/lkl-bridge/wayland-0'
    q.gssh('client-start', f'nohup env {env} weston-simple-shm >/tmp/simple-shm.log 2>&1 </dev/null & echo $! >/tmp/simple-shm.pid; sleep 4; kill -0 $(cat /tmp/simple-shm.pid)', 60)
    s1 = shot('shot-client-1')
    time.sleep(2.0)
    s2 = shot('shot-client-2')
    q.check('ubuntu-client-visible', s1 is not None and s1['other'] > 5000, dict(shot=s1, empty=empty))
    q.check('ubuntu-client-animates', s1 is not None and s2 is not None and s1['hash'] != s2['hash'] and s2['other'] > 5000, dict(s1=s1, s2=s2))
    st = q.bridge('stats-live', 'stats')
    q.check('ubuntu-memfd-exported', st.get('rights_out', 0) >= 1 and st.get('window_objs', 0) >= 1 and st.get('rights_rejected') == 0, st)
    q.gssh('client-log', 'cat /tmp/simple-shm.log; kill -0 $(cat /tmp/simple-shm.pid)')
    q.gssh('client-stop', 'kill $(cat /tmp/simple-shm.pid); sleep 1; true', 30)
    time.sleep(2.0)
    s3 = shot('shot-after-exit')
    q.check('ubuntu-window-gone', s3 is not None and s3['other'] == 0, s3)
    st = q.bridge('stats-end', 'stats')
    q.check('ubuntu-released', st.get('window_slots') == 0 and st.get('window_objs') == 0 and st.get('conns_live') == 0, st)
    # the compositor dies and returns: a fresh client works
    cb.kill_sway(q, 'sway-kill')
    cb.start_sway(q, 'sway-restart')
    q.gssh('client-start-2', f'nohup env {env} weston-simple-shm >/tmp/simple-shm2.log 2>&1 </dev/null & echo $! >/tmp/simple-shm2.pid; sleep 4; kill -0 $(cat /tmp/simple-shm2.pid)', 60)
    s4 = shot('shot-client-after-restart')
    q.check('ubuntu-client-after-restart', s4 is not None and s4['other'] > 5000, s4)
    q.gssh('client-stop-2', 'kill $(cat /tmp/simple-shm2.pid); sleep 1; true', 30)
    cb.kill_sway(q, 'sway-stop', 'TERM')
    time.sleep(2.0)
    end = q.status('end-state')
    # a full systemd guest runs its own Linux tasks (each a core thread), so the thread baseline of the fixture gates does not apply: the bridge's own
    # resources are the stats above (no slots, objects or connections) and the upcall count (sockets armed) must not have grown
    q.check('end-upcalls-not-grown', end['nupcall'] <= base['nupcall'], dict(base=base, end=end))


def main():
    gate_args = sys.argv[1:]
    slot = k5.slot_of(gate_args)

    def default(flag, value):
        if flag not in gate_args and not any(item.startswith(flag + '=') for item in gate_args):
            sys.argv.extend([flag, str(value)])
    default('--output', cb.ROOT / 'artifacts/core-wayland-ubuntu.jsonl')
    default('--ram-mib', 1024)
    default('--cmdline', k5.KERNEL_CMDLINE)
    q = UbuntuWayland('bridge')
    q.planned = ['ubuntu-endpoint-added', 'ubuntu-empty-screen', 'ubuntu-client-visible', 'ubuntu-client-animates', 'ubuntu-memfd-exported', 'ubuntu-window-gone',
                 'ubuntu-released', 'ubuntu-client-after-restart']
    q.up_args = k5.up_args_for(slot)
    q.extra = dict(ssh_port=k5.ssh_port_for(slot), ready_timeout=int(os.environ.get('K5_READY_TIMEOUT', 600)))
    return q.execute(ubuntu_gate)


if __name__ == '__main__':
    sys.exit(main())
