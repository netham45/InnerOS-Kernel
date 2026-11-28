#!/usr/bin/env python3
"""VM-tier gate of the guest ICMP echo proxy (LKL_TARGET_NET_ICMP; core/net/net_icmp.inc, core/dev/dev_net.c): a root process in the guest pings a host beyond the NAT NIC's router.

    core-icmp.py on  --blob BLOB [--slot N] [--tier 11|14]    blob built with LKL_TARGET_NET_NAT=1 LKL_TARGET_NET_ICMP=1: every echo to the target is answered
    core-icmp.py off --blob BLOB [--slot N] [--tier 11|14]    the same blob with the knob off (the behaviour before the proxy): the gateway answers, the target times out

The slot VM gets an address on its lo0 (10.99.0.1: not in the guest's 10.0.2.0/24, answered by the FreeBSD stack itself); the guest is booted with the NAT NIC (`boot --netdev`) and the Linux
fixture fixtures/icmp_proxy_probe.c is SPAWNed: it configures eth0 and pings through a raw ICMP socket (gateway, 3 echoes of 56 bytes, one of 1472 bytes, TTL 1, a host of the guest's own
subnet, which the router never gets to see: its ARP goes unanswered) and exits 0 only if the outcome matches the mode.  The core's counters are read after the run (`snapshot core --threads` writes the `ps5: stats: net-icmp` lines into the ring).
Nothing here touches a PS5: every run is on a kvmhost slot VM (record the slot in artifacts/slot-owners.json first and free it afterwards).  Ledger: artifacts/core-icmp-<mode>.jsonl.
"""
import importlib.util
import os
from pathlib import Path
import re
import sys

ROOT = Path(__file__).resolve().parents[1]
_spec = importlib.util.spec_from_file_location('core_k2', Path(__file__).with_name('core-k2.py'))
common = importlib.util.module_from_spec(_spec)
sys.modules[_spec.name] = common
_spec.loader.exec_module(common)

TARGET = '10.99.0.1'
# the harness builds the fixtures of its stage from these two tuples (an unknown stage name falls back to them)
common.ASM_FIXTURES = ()
common.C_FIXTURES = ('kmod_init', 'icmp_proxy_probe')
os.environ.setdefault('K2_BOOT_EXTRA', '--netdev')          # the NAT NIC and the host-socket layer
COUNTER = re.compile(r'(\w+)=(\d+)')


def counters(text, prefix):
    """The key=value pairs of the LAST `ps5: stats: <prefix> ` ring line (None when there is none)."""
    lines = [line for line in text.splitlines() if ('ps5: stats: ' + prefix + ' ') in line]
    return {key: int(value) for key, value in COUNTER.findall(lines[-1].split(prefix, 1)[1])} if lines else None


def gate(q, mode):
    q.run('alias-target', f'ifconfig lo0 alias {TARGET}/32 && ifconfig lo0 | grep {TARGET}')
    pid = q.spawn('icmp-probe', q.fixture_dir_linux + '/icmp_proxy_probe-linux', mode, TARGET)
    row = q.wait('icmp-probe', pid)                        # the fixture's exit status 0 = the outcome matches the mode
    q.control('snapshot-threads', 'snapshot', 'core', '--threads')
    text = q.logs('icmp-final')
    steps = {}
    for item in common.objects(text):
        if item.get('fixture') == 'icmp_proxy_probe':
            steps.setdefault(item['step'], []).append(item)
    want = mode == 'reply'
    q.check('probe-gateway-answered', bool(steps.get('gateway')) and steps['gateway'][-1].get('answered') is True, steps.get('gateway'))
    q.check('probe-target-' + mode, len(steps.get('target', [])) == 3 and all(item.get('answered') is want for item in steps['target']), steps.get('target'))
    q.check('probe-full-size-' + mode, bool(steps.get('full')) and steps['full'][-1].get('answered') is want, steps.get('full'))
    q.check('probe-ttl1-not-forwarded', bool(steps.get('ttl1')) and steps['ttl1'][-1].get('answered') is False, steps.get('ttl1'))
    q.check('probe-subnet-not-forwarded', bool(steps.get('subnet')) and steps['subnet'][-1].get('answered') is False, steps.get('subnet'))
    q.check('probe-result', bool(steps.get('result')) and steps['result'][-1].get('ok') is True and row.get('status') == 0, steps.get('result'))
    icmp = counters(text, 'net-icmp')
    sock = counters(text, 'net-icmp-sock')
    drop = counters(text, 'net-icmp-drop')
    q.emit(dict(kind='diagnostic', step='proxy-counters', icmp=icmp, sock=sock, drop=drop, dgram=steps.get('dgram')))
    if want:
        # 3 echoes + the 1472-byte one were forwarded and answered; TTL 1 was refused by the NIC's classifier; the gateway never reached the proxy; the subnet host (10.0.2.99) never produced an
        # echo frame at all: the guest ARPs for an on-link host and the router answers ARP for the gateway only (the classifier's subnet refusal is for a guest that has a neighbor entry)
        q.check('counters-requests', icmp is not None and icmp['req'] == 4 and icmp['sent'] == 4 and icmp['rep'] == 4 and icmp['rep_drop'] == 0, icmp)
        q.check('counters-no-leftover', icmp['expired'] == 0 and icmp['unmatched'] == 0 and icmp['wake'] >= 1, icmp)
        q.check('counters-socket', sock is not None and sock['state'] == 1 and sock['open'] == 1 and sock['fail'] == 0 and sock['errno'] == 0, sock)
        q.check('counters-refusals', drop is not None and drop['ttl'] == 1 and drop['dst'] == 0 and drop['ring'] == 0 and drop['table'] == 0
                and drop['nosock'] == 0 and drop['send'] == 0 and drop['down'] == 0, drop)
    else:
        q.check('counters-absent-without-the-knob', icmp is None and sock is None and drop is None, dict(icmp=icmp, sock=sock, drop=drop))


def main():
    if len(sys.argv) < 2 or sys.argv[1] not in ('on', 'off'):
        sys.exit('usage: core-icmp.py {on|off} --blob BLOB [--slot N] [--tier 11|14] [--output FILE]')
    knob = sys.argv.pop(1)
    mode = 'reply' if knob == 'on' else 'timeout'
    options = sys.argv[1:]
    if '--output' not in options:
        sys.argv.extend(['--output', str(ROOT / f'artifacts/core-icmp-{knob}.jsonl')])
    if '--ram-mib' not in options:
        sys.argv.extend(['--ram-mib', '256'])
    q = common.Qualification('icmp')
    q.up_args = ()
    q.planned = ['probe-gateway-answered', 'probe-target-' + mode, 'probe-full-size-' + mode, 'probe-ttl1-not-forwarded', 'probe-subnet-not-forwarded', 'probe-result']
    return q.execute(lambda value: gate(value, mode))


if __name__ == '__main__':
    sys.exit(main())
