#!/usr/bin/env python3
"""Runs in the FreeBSD VM as root, started by check.py relaunch: relaunch.py CONFIG RUN. A desktop whose GPU queue has stopped and whose freed
textures are never given back is killed (gpud and the compositor are one process, as on the console), the core is stopped, and the next desktop
starts over the same core and the same disk. Every launch keeps its evidence in RUN/launch-N; outcome.json says what failed.

Between two launches, as on the console: the guest's disks are frozen, HALT is repeated until it says 0, once more it must say 0 at once. Then RESET
or an unload and load of the module, in turns. Both refuse while the core has a thread, callout, upcall, process or wired memory left."""
import json
import os
import re
import signal
import sys
import threading
import time
import traceback
from pathlib import Path

import drive
from drive import CTL, Dead, SERVER, app, close, gpu_stats, guest, sh, spawn, step, wait_for, waiting

TOP, CONFIG = drive.RUN, drive.CONFIG


def launch(n, root, load):
    drive.RUN = TOP / f'launch-{n}'
    drive.RUN.mkdir()
    drive.stats.clear()
    drive.count = drive.still = 0
    drive.last_shot, drive.stopping = None, threading.Event()
    row = {'n': n, 'module': 'loaded' if load else 'reset'}
    start = time.monotonic()
    threading.Thread(target=drive.sampler, daemon=True).start()
    drive.boot(root, load)
    wait_for('guest ssh', lambda: guest('true', 15) is not None, 240, 2)
    drive.login()
    step('desktop at rest', lambda: None, changes=False)
    row['desktop_s'] = round(time.monotonic() - start, 1)
    return row


def freeze(row):
    """Freed textures are held, then the desktop stands still with requests in the GPU queue."""
    (SERVER / 'freeze.pages').touch()
    for _ in range(2):
        step('open Konsole', app('konsole', 'konsole'), settle=2)
        step('open Dolphin', app('dolphin', 'dolphin /usr/share'), settle=2)
        step('close both', close('dolphin', 'konsole'), settle=2)
    time.sleep(6)                                    # the core says after 5 s that a resource is held
    ring = (drive.RUN / 'core-ring.log').read_text(errors='replace')
    row['held'] = len(set(re.findall(r'still waiting kind=\d+ res=(\d+)', ring)))
    (SERVER / 'freeze.queue').touch()
    guest('systemd-run --user --quiet --collect --unit=dg-dolphin dolphin /usr/share', 20)

    def stopped():
        recent = [r['gpu'] for r in drive.stats[-6:] if r['gpu']]       # 10 s without a new picture while requests wait
        return len(recent) == 6 and len({g['sc_frames'] for g in recent}) == 1 and all(waiting(g) > 0 for g in recent)
    wait_for('the frozen picture', stopped, 90)
    row['waiting'] = waiting(gpu_stats() or drive.stats[-1]['gpu'])


def stop(row, kill):
    """What the console's exit handler and next loader do with the core. Returns the reasons why it isn't clean."""
    bad = []
    compositor = drive.children['compositor']
    if kill:
        os.killpg(compositor.pid, signal.SIGKILL)
        compositor.wait(30)
    row['freeze_disks'] = sh([CTL, 'storage', 'freeze'], timeout=90).returncode      # 2: this core's lklctl can't do it yet
    began, tries = time.monotonic(), []
    while time.monotonic() - began < 120:
        r = sh([CTL, 'halt'], timeout=300)
        tries.append(r.returncode)
        if r.returncode == 0:
            break
        time.sleep(0.2)
    row['halt_s'], row['halt_tries'] = round(time.monotonic() - began, 1), len(tries)
    if tries[-1]:
        bad.append(f'HALT refuses for {row["halt_s"]:.0f} s: {(r.stdout + r.stderr).strip()[-200:]}')
    elif row['halt_s'] > 60:                         # the console's exit handler first declares the core dead, which is faster; here HALT stops a running guest
        bad.append(f'HALT took {row["halt_s"]} s')
    began = time.monotonic()
    again = sh([CTL, 'halt'], timeout=120).returncode
    if again or time.monotonic() - began > 2:
        bad.append(f'the second HALT: {again} after {time.monotonic() - began:.1f} s')
    drive.stopping.set()
    time.sleep(2)
    (SERVER / 'halted').touch()
    ring = (drive.RUN / 'core-ring.log').read_text(errors='replace')
    if refused := re.findall(r'[^\n]*gpu-guest-pages[^\n]*', ring):
        bad.append(f'guest pages the GPU server kept: {refused[-1][:200]}')
    if (leak := re.findall(r'core: LEAK total=(\d+)', ring)) != ['0']:
        bad.append(f'the core still has memory after HALT, or did not say: LEAK total={leak}')
    if not kill:
        row['compositor_exit'] = compositor.wait(40)
    return bad


def main():
    rows, launches = [], CONFIG['launches']
    root = drive.disks()
    try:
        load = True
        for n in range(1, launches + 1):
            row = {'n': n}
            rows.append(row)
            try:
                row.update(launch(n, root, load))
                last = n == launches
                if last:
                    guest('sync; true')
                else:
                    freeze(row)
                bad = stop(row, kill=not last)
            except Dead as error:
                bad = [str(error)]
                drive.save('dead')
            row['bad'] = bad
            print(json.dumps(row), flush=True)
            if bad:
                break
            load = n % 2 == 0 or last                # RESET and a new load in turns; at the end the module must go
            if load:
                drive.children['ring'].terminate()   # it holds the device open
                drive.children['ring'].wait(20)
                what, r = 'unload', sh(['kldunload', 'lkl_loader'], timeout=120)
            else:
                what, r = 'reset', sh([CTL, 'reset'], timeout=120)
                drive.children['ring'].terminate()
                drive.children['ring'].wait(20)
            row[what] = r.returncode
            if r.returncode:
                bad.append(f'{what}: {(r.stdout + r.stderr).strip()[-200:]}')
                print(json.dumps(row), flush=True)
                break
        (TOP / 'outcome.json').write_text(json.dumps({'launches': rows}, indent=1))
    except BaseException:
        (TOP / 'outcome.json').write_text(json.dumps({'launches': rows, 'broken': traceback.format_exc()[-1500:]}, indent=1))
        raise
    finally:
        drive.stopping.set()
        for child in drive.children.values():
            if child.poll() is None:
                os.killpg(child.pid, signal.SIGKILL)
        for name in ('upper.img', 'swap.img'):
            (TOP / name).unlink(missing_ok=True)
        (TOP / 'vm-kernel.txt').write_text(sh(['dmesg']).stdout[-20000:])


if __name__ == '__main__':
    main()
