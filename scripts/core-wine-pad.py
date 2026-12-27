#!/usr/bin/env python3
"""How old a controller's input is when a Windows game sees it, under Proton's Wine on the stock Ubuntu guest, with every CPU busy.

    core-wine-pad.py --slot N --tier 14 --smp 8 --ncpus 8 --blob BLOB [--output F]

scripts/core-pad-lag.py ends at the guest's evdev.  This goes on to XInput: fixtures/pad_lag_host.c moves both sticks 250 times a second, as the compositor posts them, SDL makes a report of every
axis that moved, and Wine takes each one through its driver process and wineserver, about 17 waits.  Reports that come faster than that queue without a limit and the game sees the controller later
and later; a mouse has no such queue.  The guest's evdev therefore gives Wine the sticks only as fast as it works them off, and the threads that do it priority (kernel/drivers/input/evdev.c, wine_sticks).
fixtures/wineapps/wine_pad.c says once a second how old the newest report is, and how many came.  Wine is the one of core-wine-reads.py, started anew for each measurement.

  wine-pad-idle     nothing beside it, without wine_sticks and with it
  wine-pad-loaded   the same beside eight computing threads and twelve that work half of the time (fixtures/first_use.c starve), on 8 CPUs, with the console's CPU sharing
                    (kern.lkl_loader.console_sched: 1 = a woken thread waits behind the computing ones, 2 = it goes first, core/include/lkl_wake_first.h)
  With wine_sticks nine of ten looks must see a report not older than WINE_PAD_MS (default 50) and the last second too, and the game sees nine of ten changes of a
  button that changes every 128 ms (all of them, unless it does not get to look in time itself).
"""
import importlib.util
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile

HERE = Path(__file__).resolve().parent
ROOT = HERE.parent


def load(name, file):
    spec = importlib.util.spec_from_file_location(name, HERE / file)
    module = importlib.util.module_from_spec(spec)
    sys.modules[name] = module
    spec.loader.exec_module(module)
    return module


wr = load('core_wine_reads_base', 'core-wine-reads.py')
gpu = load('core_gpu_for_wine_pad', 'core-gpu.py')
common = wr.sw.common
GUEST = gpu.GUEST
PLAYER = '/tmp/pad_lag_host'
SECONDS = int(os.environ.get('WINE_PAD_SECONDS', '20'))
LIMIT_MS = float(os.environ.get('WINE_PAD_MS', '50'))

RUN = r'''#!/bin/bash
# run.sh START SECONDS BUSY
cd /tmp
[ $3 = 1 ] && { ./first_use starve $(($2 + 14)) 8 12 500 500 > busy.txt & }
env WINEDEBUG=-all ''' + wr.ENV + ' ' + wr.BIN + r'''/wineserver -k; sleep 1
env WINEDEBUG=-all ''' + wr.ENV + ' ' + wr.BIN + r'''/wine wine_pad.exe $1 $2 2> err.txt; echo rc=$?
tail -3 err.txt
wait; [ $3 = 1 ] && cat busy.txt
exit 0
'''


class PadGate(wr.ReadsGate):
    mgmt = gpu.Gpu.mgmt

    def control(self, step, *arguments, required=True):
        if arguments[:1] == ('boot',):
            arguments += ('--pad-input',)
        return super().control(step, *arguments, required=required)

    def player(self):
        """The controller, before Wine starts; returns when its report 0 was read."""
        self.invoke('wp-sync-player', 'sync', 'fixtures/pad_lag_host.c', 'fixtures/pad_lag.h')
        self.run('wp-build-player', f'cd {GUEST}/fixtures && cc -O2 -Wall -Wextra -pthread -I{GUEST}/core/include -o {PLAYER} pad_lag_host.c', 120)
        out = self.mgmt('wp-player', f'nohup rtprio 4 {PLAYER} sticks </dev/null >{PLAYER}.out 2>&1 & echo $! >{PLAYER}.pid; sleep 1; cat {PLAYER}.out')
        return re.search(r'start (\d+)', out)[1]


def built():
    with tempfile.TemporaryDirectory() as tmp:
        exe, elf = Path(tmp) / 'wine_pad.exe', Path(tmp) / 'first_use'
        subprocess.run(['x86_64-w64-mingw32-gcc', '-O2', '-Wall', '-o', exe, ROOT / 'fixtures/wineapps/wine_pad.c'], check=True)
        subprocess.run(['gcc', '-std=gnu11', '-O2', '-static', '-pthread', '-o', elf, ROOT / 'fixtures/first_use.c'], check=True)
        return {'wine_pad.exe': exe.read_bytes(), 'first_use': elf.read_bytes(), 'run.sh': RUN.encode()}


def gate(q):
    files = built()
    q.wait_ssh()
    q.gssh('grow-root', 'sudo -n resize2fs /dev/vda 2>&1 | tail -2', 300, required=False)
    for name, data in files.items():
        wr.put(q, name, data)
    q.gssh('apt', 'sudo -n apt-get -o APT::Update::Error-Mode=any update && sudo -n env DEBIAN_FRONTEND=noninteractive apt-get install -y libsdl2-2.0-0 xz-utils', 1800)
    q.gssh('rights', "echo 'KERNEL==\"event*\", MODE=\"0666\"' | sudo -n tee /etc/udev/rules.d/99-pad.rules && sudo -n udevadm control --reload", 60)
    start = q.player()
    q.gssh('wine-fetch', f'cd /tmp && curl -fsSL --retry 5 -o w.tar.xz {wr.URL} && test "$(sha256sum w.tar.xz | cut -c1-64)" = {wr.SHA} && sudo tar -xf w.tar.xz -C /opt && rm w.tar.xz && {wr.BIN}/wine --version', 1800)
    out = q.gssh('wineboot', f'env WINEDEBUG=-all {wr.ENV} timeout 1200 {wr.BIN}/wine wineboot --init > /tmp/wineboot.log 2>&1; echo rc=$?; tail -5 /tmp/wineboot.log; '
                             f'(env {wr.ENV} setsid {wr.BIN}/wineserver -p > /dev/null 2>&1 &)', 1300)
    q.check('wine-pad-prefix', 'rc=0' in out, out)

    def measured(label, busy, held):
        q.gssh(f'pad-{label}-sticks', f'echo {held} | sudo -n tee /sys/module/evdev/parameters/wine_sticks', 60)
        out = q.gssh(f'pad-{label}', f'/tmp/run.sh {start} {SECONDS} {busy}', SECONDS + 200, required=False)
        row = re.search(r'WINE_PAD looks=(\d+) p50_us=(\d+) p90_us=(\d+) p99_us=(\d+) max_us=(\d+)', out)
        q.check(f'wine-pad-{label}-ran', 'rc=0' in out and row, out[-1500:])
        got = dict(zip(('looks', 'p50_us', 'p90_us', 'p99_us', 'max_us'), map(int, row.groups())), by_second_ms=[int(us) // 1000 for us in re.findall(r'^second .*p50_us=(\d+)', out, re.M)],
                   reports=[int(n) for n in re.findall(r'^second .*reports=(\d+)', out, re.M)][1:], busy=(common.objects(out) or [None])[-1])
        got['button'] = dict(zip(('changes', 'p50_us', 'p90_us', 'max_us'), map(int, re.search(r'BUTTON changes=(\d+) p50_us=(\d+) p90_us=(\d+) max_us=(\d+)', out).groups())))
        q.emit(dict(kind='wine-pad', label=label, wine_sticks=held, result=got))
        if held:
            q.check(f'wine-pad-{label}-in-time', got['p90_us'] <= LIMIT_MS * 1000 and got['by_second_ms'][-1] <= LIMIT_MS and got['button']['changes'] >= SECONDS * 1000 / 128 * .9, got)

    def idle():
        for held in (0, 1):
            measured(f'idle-{held}', 0, held)
    q.gate('wine-pad-idle', idle)

    def loaded():
        for rule in (1, 2):
            q.run(f'wp-rule-{rule}', f'sysctl kern.lkl_loader.console_sched={rule}')
            for held in (0, 1):
                measured(f'loaded-rule{rule}-{held}', 1, held)
    q.gate('wine-pad-loaded', loaded)
    q.run('wp-player-end', f'kill $(cat {PLAYER}.pid)', required=False)


def main():
    args = sys.argv[1:]
    slot = wr.k5.slot_of(args)

    def default(flag, value):
        if flag not in args and not any(item.startswith(flag + '=') for item in args):
            sys.argv.extend([flag, str(value)])
    default('--output', ROOT / 'artifacts/core-wine-pad.jsonl')
    default('--ram-mib', 2048)
    default('--cmdline', wr.k5.KERNEL_CMDLINE)
    q = PadGate('wine-pad')
    q.planned = ['wine-pad-prefix', 'wine-pad-idle', 'wine-pad-loaded']
    q.up_args = wr.k5.up_args_for(slot)
    q.extra = dict(ssh_port=wr.k5.ssh_port_for(slot), ready_timeout=int(os.environ.get('K5_READY_TIMEOUT', 900)))
    return q.execute(gate)


if __name__ == '__main__':
    sys.exit(main())
