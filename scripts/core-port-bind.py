#!/usr/bin/env python3
"""Verify 1:1 guest TCP/UDP binds and native traffic in a disposable FreeBSD VM."""
import importlib.util
import os
from pathlib import Path
import shlex
import subprocess
import sys
import time


spec = importlib.util.spec_from_file_location('core_k2', Path(__file__).with_name('core-k2.py'))
common = importlib.util.module_from_spec(spec)
sys.modules[spec.name] = common
sys.path.insert(0, str(Path(__file__).with_name('kvm-kmod')))
from k6_probes import default_key, management_ssh
spec.loader.exec_module(common)
common.ASM_FIXTURES = ()
common.C_FIXTURES = ('kmod_init', 'k5_setup', 'port_bind')
LABELS = ('tcp4', 'udp4', 'tcp6', 'udp6')


def gate(q):
    setup = q.spawn('setup-loopback', q.fixture_dir_linux + '/k5_setup-linux', 'socket')
    exited = q.wait('setup-loopback', setup)
    q.check('guest-loopback-up', exited.get('status') == 0, exited)
    q.invoke('sync-native-probe', 'sync', 'fixtures/port_bind.c')
    native = shlex.quote(q.work + '/port-bind')
    bank = shlex.quote(q.work + '/ports')
    source = shlex.quote(common.GUEST + '/fixtures/port_bind.c')
    q.run('build-native-probe', f'cc -std=c99 -O2 -Wall -Wextra {source} -o {native}')
    # Start outside the harness's FreeBSD timeout process reaper.
    hold = f'{native} hold >{bank} 2>{bank}.err </dev/null & echo $! >{bank}.pid'
    started = subprocess.run([*management_ssh(q.args.host, q.args.slot, default_key()),
                              '/bin/sh -c ' + shlex.quote(hold)],
                             capture_output=True, text=True, timeout=15)
    q.check('start-native-reservation', started.returncode == 0, started.stderr)
    try:
        row = q.run('read-native-reservations',
                    f'for n in 1 2 3 4 5; do if [ "$(wc -l <{bank})" -eq 4 ]; then '
                    f'cat {bank}; exit; fi; sleep 1; done; cat {bank}.err >&2; exit 1')
        wanted = [int(p) for p in row['stdout'].split()]
        if len(wanted) != 8:
            raise ValueError(f'expected eight native ports, got {wanted}')
        pid = q.spawn('guest-port-bind', q.fixture_dir_linux + '/port_bind-linux', 'guest', *wanted)
        deadline = time.monotonic() + 12
        ports = {}
        while time.monotonic() < deadline:
            for item in common.objects(q.logs('guest-bound-ports')):
                if item.get('port_bind') in LABELS:
                    ports[item['port_bind']] = item
            if len(ports) == len(LABELS):
                break
            time.sleep(0.2)
        q.check('guest-reported-native-ports', len(ports) == len(LABELS), ports)
        to_probe = []
        for i, label in enumerate(LABELS):
            item = ports[label]
            q.check(label + '-port-assignment', (item['busy'], item['fixed']) == tuple(wanted[2*i:2*i+2])
                    and item['ephemeral'] not in (0, item['fixed'], item['busy']), item)
            to_probe += [item['fixed'], item['ephemeral']]
        q.run('native-traffic-to-guest', shlex.join([q.work + '/port-bind', 'probe', *map(str, to_probe)]), limit=25)
        exited = q.wait('guest-port-bind', pid)
        q.check('guest-received-native-traffic', exited.get('status') == 0, exited)
    finally:
        q.run('cleanup-native-reservation', f'kill "$(cat {bank}.pid)"; rm -f {bank} {bank}.pid {bank}.err {native}', required=False)


if __name__ == '__main__':
    os.environ['K2_BOOT_EXTRA'] = (os.environ.get('K2_BOOT_EXTRA', '') + ' --netdev').strip()
    q = common.Qualification('port-bind')
    q.planned = ['guest-reported-native-ports', *[label + '-port-assignment' for label in LABELS],
                 'guest-received-native-traffic']
    sys.exit(q.execute(gate))
