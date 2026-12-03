#!/usr/bin/env python3
"""Measure independent 60 Hz timer progress during cgroup swap-out and page-in.

Run as root on a disposable VM: no settings are changed and the cgroup is removed.
"""
import errno
import json
import mmap
import os
import time
from pathlib import Path

SIZE = 256 << 20
PAGE = 4096
PERIOD_NS = 16_666_667
CGROUP = Path('/sys/fs/cgroup') / f'storage-pageout-{os.getpid()}'


def snapshot(phase):
    keys = {'pswpin', 'pswpout', 'pgmajfault', 'workingset_refault_file',
            'allocstall_normal', 'pgscan_direct', 'pgscan_kswapd'}
    vmstat = {k: int(v) for k, v in
              (line.split()[:2] for line in Path('/proc/vmstat').read_text().splitlines())
              if k in keys}
    disks = {parts[2]: parts[3:] for line in Path('/proc/diskstats').read_text().splitlines()
             if (parts := line.split())[2] in ('vda', 'vdc')}
    psi = {name: Path('/proc/pressure', name).read_text().replace('\n', ';')
           for name in ('cpu', 'io', 'memory')}
    print('SNAP', json.dumps({'phase': phase, 'monotonic_ns': time.monotonic_ns(),
                              'vmstat': vmstat, 'diskstats': disks, 'psi': psi,
                              'swap_current': int((CGROUP / 'memory.swap.current').read_text())}),
          flush=True)


def timer_loop(phase):
    samples = {step: [] for step in range(4)}
    due = time.monotonic_ns() + PERIOD_NS
    while (step := phase[0]) < 4:
        remaining = due - time.monotonic_ns()
        if remaining > 0:
            time.sleep(remaining / 1e9)
        late = max(0, time.monotonic_ns() - due)
        samples[step].append(late)
        due += PERIOD_NS
        if late > PERIOD_NS:
            due = time.monotonic_ns() + PERIOD_NS
    for step, values in samples.items():
        values.sort()
        print('TIMER_PHASE', json.dumps({
            'phase': step, 'ticks': len(values),
            'late_p99_ms': round(values[min(len(values)-1, int(len(values) * .99))]/1e6, 3) if values else None,
            'late_max_ms': round(values[-1]/1e6, 3) if values else None,
            'missed_frames': sum(value > PERIOD_NS for value in values)}), flush=True)


def hog(pipe_in, pipe_out):
    (CGROUP / 'cgroup.procs').write_text(str(os.getpid()))
    pages = mmap.mmap(-1, SIZE, flags=mmap.MAP_PRIVATE | mmap.MAP_ANONYMOUS,
                      prot=mmap.PROT_READ | mmap.PROT_WRITE)
    for page in range(SIZE // PAGE):
        pages[page * PAGE:page * PAGE + 8] = (
            page * 0x9e3779b97f4a7c15 & ((1 << 64) - 1)).to_bytes(8, 'little')
    os.write(pipe_out, b'R')
    if os.read(pipe_in, 1) != b'V':
        os._exit(1)
    start = time.monotonic_ns()
    for page in range(SIZE // PAGE):
        assert pages[page * PAGE:page * PAGE + 8] == (
            page * 0x9e3779b97f4a7c15 & ((1 << 64) - 1)).to_bytes(8, 'little'), page
    print('RETOUCH_NS', time.monotonic_ns() - start, flush=True)
    os._exit(0)


def main():
    CGROUP.mkdir()
    ready_read, ready_write = os.pipe()
    start_read, start_write = os.pipe()
    hog_pid = os.fork()
    if hog_pid == 0:
        os.close(ready_read)
        os.close(start_write)
        hog(start_read, ready_write)
        os._exit(0)
    os.close(ready_write)
    os.close(start_read)
    phase = mmap.mmap(-1, PAGE, flags=mmap.MAP_SHARED | mmap.MAP_ANONYMOUS)
    timer_pid = 0
    try:
        assert os.read(ready_read, 1) == b'R', 'memory hog did not populate its pages'
        timer_pid = os.fork()
        if timer_pid == 0:
            timer_loop(phase)
            os._exit(0)
        snapshot('before')
        time.sleep(2)
        snapshot('baseline')
        phase[0] = 1
        start = time.monotonic_ns()
        attempts = 0
        for attempt in range(48):
            try:
                (CGROUP / 'memory.reclaim').write_text('64M')
            except OSError as exc:
                if exc.errno != errno.EAGAIN:
                    raise
            attempts = attempt + 1
            if int((CGROUP / 'memory.swap.current').read_text()) >= 128 << 20:
                break
            time.sleep(.05)
        swapped = int((CGROUP / 'memory.swap.current').read_text())
        print('RECLAIM', json.dumps({'elapsed_ns': time.monotonic_ns() - start,
                                     'attempts': attempts, 'bytes_swapped': swapped}), flush=True)
        assert swapped >= 128 << 20, 'less than 128 MiB of anonymous memory swapped out'
        snapshot('after_pageout')
        phase[0] = 2
        os.write(start_write, b'V')
        _, status = os.waitpid(hog_pid, 0)
        hog_pid = 0
        assert os.waitstatus_to_exitcode(status) == 0, 'page-in data check failed'
        snapshot('after_pagein')
        phase[0] = 3
        time.sleep(2)
        snapshot('recovered')
        print('PASS: verified 256 MiB of anonymous pages after swap-in', flush=True)
    finally:
        phase[0] = 4
        if timer_pid:
            os.waitpid(timer_pid, 0)
        if hog_pid:
            os.write(start_write, b'X')
            os.waitpid(hog_pid, 0)
        os.close(ready_read)
        os.close(start_write)
        CGROUP.rmdir()


if __name__ == '__main__':
    main()
