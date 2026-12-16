#!/usr/bin/env python3
"""Read an actual blocked pipe reader's wchan/stack in a root LKL guest."""
import os
from pathlib import Path
import select
import signal
import time


def check_pipe_reader(knob):
    modes = (0, 1, 0, 1)
    read_fd, write_fd = os.pipe()
    ready_read, ready_write = os.pipe()
    pid = os.fork()
    if pid == 0:
        os.close(write_fd)
        os.close(ready_read)
        for _ in modes:
            os.write(ready_write, b'r')
            if os.read(read_fd, 1) != b'x':
                os._exit(1)
        os._exit(0)

    os.close(read_fd)
    os.close(ready_write)
    proc = Path(f'/proc/{pid}/task/{pid}')
    try:
        for i, enabled in enumerate(modes):
            assert select.select([ready_read], [], [], 3)[0], 'pipe reader not ready'
            assert os.read(ready_read, 1) == b'r'
            deadline = time.monotonic() + 3
            while time.monotonic() < deadline:
                if (proc / 'stat').read_text().rsplit(')', 1)[1].split()[0] == 'S':
                    break
                time.sleep(0.005)
            else:
                raise AssertionError(f'{pid} never blocked in read')

            # A first read can race switch-out or fail to acquire pi_lock.  Without the full capture schedule()'s own six return addresses (twelve with hung-task
            # detection) still resolve wchan and the stack of a sleeping task: that is what a hung-task report prints in production.
            while True:
                wchan = (proc / 'wchan').read_text().strip()
                stack = (proc / 'stack').read_text()
                if (wchan != '0' and 'pipe_read' in stack) or time.monotonic() >= deadline:
                    break
                time.sleep(0.005)
            print(f'collect={enabled} tid={pid} wchan={wchan}\n{stack}')
            assert wchan == 'pipe_read', wchan
            assert 'pipe_read' in stack, stack
            if enabled:
                assert 'ksys_read' in stack, stack      # the full capture reaches the syscall
                assert len(stack.splitlines()) <= 8, stack
            else:
                assert len(stack.splitlines()) <= 12, stack
            if i + 1 < len(modes):
                knob.write_text(f'{modes[i + 1]}\n')
            os.write(write_fd, b'x')
    except BaseException:
        os.kill(pid, signal.SIGKILL)
        raise
    finally:
        os.close(ready_read)
        os.close(write_fd)
        _, status = os.waitpid(pid, 0)
    assert status == 0, status


def main():
    current = Path('/proc/self/stack').read_text()
    assert 'proc_pid_stack' in current, current
    knob = Path('/proc/sys/kernel/lkl_sleep_stack')
    original = knob.read_text()
    try:
        knob.write_text('0\n')
        check_pipe_reader(knob)
    finally:
        knob.write_text(original)
    print('sleep stack and wchan: PASS')


if __name__ == '__main__':
    main()
