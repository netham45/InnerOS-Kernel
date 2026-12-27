#!/usr/bin/env python3
"""How long a controller's input takes to a guest program while a game takes every CPU and the GPU's queue never rests, beside a USB mouse's over usbipd, in the core VM
(fixtures/pad_lag.c in the guest, fixtures/pad_lag_host.c on FreeBSD).

The time starts when the report was read: from Sony's library on the console, here from the time stamp counter right before the same call into the core that the
compositor makes. The mouse's starts when usbipd has the report. What is not in it: the compositor asks Sony's library every 4 ms, whatever the load; and the way from evdev to a Windows game, scripts/core-wine-pad.py.
The CPUs are shared by the console's rules (kern.lkl_loader.console_sched, scripts/core-first-use.py).

  pl-idle     nothing beside it
  pl-loaded   eight computing threads, twelve that work half of the time, and four programs that send the GPU fenced work without a pause, on 8 CPUs: the controller's input is at the
              guest's evdev no later than the mouse's (mean and 99 of 100), none is lost, and the computing threads get their turns
  pl-replug   a button that goes down in the moment the controller is plugged in is not lost

  python3 scripts/core-pad-lag.py --slot N --tier 14 --smp 8 --ncpus 8 --ram-mib 1024 --blob build/<private>/lkl-core.bin --output artifacts/pad-lag.jsonl
"""
import importlib.util
import os
from pathlib import Path
import sys
import time

ROOT = Path(__file__).resolve().parents[1]


def load(name, file):
    spec = importlib.util.spec_from_file_location(name, ROOT / 'scripts' / file)
    module = importlib.util.module_from_spec(spec)
    sys.modules[name] = module
    spec.loader.exec_module(module)
    return module


gpu = load('core_gpu_base', 'core-gpu.py')
fu = load('core_first_use_base', 'core-first-use.py')
th, base, common = fu.th, fu.base, fu.common
common.C_FIXTURES = ('kmod_init', 'first_use', 'gpu_probe', 'pad_lag')

SECONDS = int(os.environ.get('PAD_LAG_SECONDS', '15'))
PAUSE_MS = float(os.environ.get('PAD_LAG_PAUSE_MS', '500'))        # a shared test host alone makes pauses of a third of a second
PLAYER = '/tmp/pad_lag_host'


class PadLag(fu.FirstUse):
    boot_peer = True
    mgmt, start_peer, prepare_native = gpu.Gpu.mgmt, gpu.Gpu.start_peer, gpu.Gpu.prepare_native

    def __init__(self):
        super().__init__()
        common.Qualification.__init__(self, 'pad-lag')

    def control(self, step, *arguments, required=True):
        if step == 'boot':
            self.prepare_native()
            arguments += ('--netdev', '--pad-input', '--gpu', gpu.SERVER_DIR, gpu.SOCK)       # without a network the core looks for no usbipd
        return super().control(step, *arguments, required=required)

    def player(self):
        """Both devices, until the VM goes."""
        self.invoke('pl-sync-player', 'sync', 'fixtures/pad_lag_host.c', 'fixtures/pad_lag.h')
        self.run('pl-build-player', f'cd {common.GUEST}/fixtures && cc -O2 -Wall -Wextra -pthread -I{self.abi} -o {PLAYER} pad_lag_host.c', 120)
        # as on the console, what serves the guest is ahead of the guest's threads
        self.mgmt('pl-player', f'rtprio 6 -$(cat {gpu.PEER_PID}); nohup rtprio 4 {PLAYER} </dev/null >{PLAYER}.out 2>&1 & echo $! >{PLAYER}.pid; '
                               f'sleep 1; cat {PLAYER}.out; grep -q ready {PLAYER}.out')

    def said(self, mark):
        return [r for r in common.objects(self.console_text[mark:]) if r.get('fixture') in ('pad_lag', 'first_use')]

    def lag(self, label, load):
        mark = len(self.console_text)
        pid = self.spawn('pl-' + label, '/mnt/fixtures/pad_lag-linux', 'lag', str(SECONDS), str(load))
        time.sleep(SECONDS + 5)                 # under the load FreeBSD's own programs get no CPU, sshd neither
        row = self.long_wait('pl-' + label + '-wait', pid, SECONDS + 90)
        got = {r.get('event'): r for r in self.said(mark)}
        self.emit(dict(kind='pad-lag', label=label, result=got))
        self.check(f'pl-{label}-ran', row.get('status') == 0 and got.get('lag', {}).get('ok') is True, dict(row=row, got=got))
        return got


def suite(q):
    q.gate('pl-player', q.player)
    q.rule(2)
    q.gate('pl-idle', lambda: q.lag('idle', 0))

    def loaded():
        got = q.lag('loaded', 1)
        pad, mouse = got['lag']['pad'], got['lag']['usbipd']
        q.check('pl-pad-as-fast-as-usbipd', all(pad['evdev'][k] <= mouse['evdev'][k] for k in ('mean_us', 'p99')), dict(pad=pad['evdev'], usbipd=mouse['evdev']))
        q.check('pl-nothing-lost', not pad['late'] and not pad['dropped'], pad)
        q.check('pl-no-starvation', got['starve']['longest_pause_ms'] <= PAUSE_MS, got['starve'])
    q.gate('pl-loaded', loaded)

    def replug():
        mark = len(q.console_text)
        pid = q.spawn('pl-replug', '/mnt/fixtures/pad_lag-linux', 'replug')
        end = time.monotonic() + 30
        while not any(r.get('event') == 'plugged' for r in q.said(mark)) and time.monotonic() < end:
            q.logs('pl-replug-ready')
        q.run('pl-replug-signal', f'kill -USR1 $(cat {PLAYER}.pid)')
        row = q.long_wait('pl-replug-wait', pid, 40)
        q.check('pl-replug-button', row.get('status') == 0, dict(row=row, got=q.said(mark)))
    q.gate('pl-replug', replug)

    bad = [line for line in q.logs('pl-log').splitlines() if th.BAD_KERNEL.search(line)]
    q.check('pl-kernel-log-clean', not bad, bad[:12])
    q.run('pl-player-end', f'kill $(cat {PLAYER}.pid)', required=False)


def main():
    th.DATA_MIB = th.SWAP_MIB = 64
    q = PadLag()
    q.args_extra = dict(pagecache_cycles=0, k0_cycles=0)
    q.planned = ['k0-loader', 'pl-player', 'pl-idle', 'pl-loaded', 'pl-replug']
    return base.run_guarded(q, suite)


if __name__ == '__main__':
    sys.exit(main())
