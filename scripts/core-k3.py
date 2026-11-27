#!/usr/bin/env python3
"""Qualify K3 threads, signal conversion, lazy frames and endpoint teardown."""
import importlib.util
from pathlib import Path
import shlex
import sys
import time

_spec = importlib.util.spec_from_file_location('core_k2', Path(__file__).with_name('core-k2.py'))
common = importlib.util.module_from_spec(_spec)
sys.modules[_spec.name] = common
_spec.loader.exec_module(common)
THREAD_CHECKS = ('cross_cpu_futex', 'thread_signal_tls',
                 'pthreads_cross_cpu_futex', 'pthread_cancel', 'busy_sigalrm',
                 'sigsegv_rt_sigreturn_avx', 'sigfpe_rt_sigreturn_avx',
                 'sigill_rt_sigreturn_avx', 'faults_and_avx', 'arch_prctl')




def field(q, step, value, key, kind=int):
    q.check(step + '-schema-' + key,
            isinstance(value, dict) and key in value and type(value[key]) is kind,
            details={'required': key, 'record': value}, blocked=True)
    return value[key]


def tasks(q, step):
    snapshot = q.snapshot(step)
    entries = field(q, step, snapshot, 'entries', list)
    for entry in entries:
        for key in ('linux_pid', 'linux_tgid', 'linux_ppid', 'bsd_pid', 'bsd_tid'):
            field(q, step, entry, key)
    return entries


def await_marker(q, step, predicate, timeout=60):
    deadline = time.monotonic() + timeout
    while True:
        text = q.logs(step + '-logs')
        found = [item for item in common.objects(text) if predicate(item)]
        if found:
            if found[-1].get('event') == 'selftest' or found[-1].get('fixture') == 'kmod_threads':
                q.check(step + '-marker-ok', field(q, step, found[-1], 'ok', bool),
                        details=found[-1], blocked=found[-1].get('blocked') is True)
            q.check(step, True, details=found[-1])
            return found[-1]
        if time.monotonic() >= deadline:
            q.check(step, False, details={'required': 'fixture JSON marker', 'console': text},
                    blocked=True)
        time.sleep(0.2)


def simple_fixture(q, name):
    pid = q.spawn(name + '-spawn', q.fixture_dir_linux + '/' + name + '-linux')
    q.wait(name + '-wait', pid, expected_status=0)
    q.check(name, True, details={'linux_pid': pid, 'wait_status': 0})


def threads(q):
    go_path = q.fixture_dir_linux + '/threads-go-' + str(time.time_ns())
    binary = q.fixture_dir_linux + '/kmod_threads-linux'
    pid = q.spawn('kmod_threads-spawn', binary, '--native-cpus', go_path)
    reaped = False
    try:
        ready = await_marker(q, 'threads-cpu-ready', lambda item:
                             item.get('fixture') == 'kmod_threads' and item.get('event') == 'cpu_ready'
                             and item.get('linux_pid') == pid)

        def affinity():
            entries = tasks(q, 'threads-native-tids')
            native_tids = []
            for key, cpu in (('main_tid', 0), ('worker_tid', 1)):
                linux_tid = field(q, 'threads-cpu-ready', ready, key)
                # linux_pid is the thread group id; the task's own id is linux_tid (LKL_SNAP_TASK_LINUX_TID blobs; older blobs only have linux_pid)
                matches = [entry for entry in entries if entry.get('linux_tid', entry['linux_pid']) == linux_tid]
                q.check('threads-native-' + key, len(matches) == 1 and matches[0]['bsd_tid'] > 0, matches)
                bsd_tid = matches[0]['bsd_tid']
                native_tids.append(bsd_tid)
                q.run('threads-pin-' + key, f'cpuset -t {bsd_tid} -l {cpu}')
            q.check('threads-distinct-native-tids', len(set(native_tids)) == 2, native_tids)

        pinned = q.gate('threads-affinity', affinity)

        def release():
            helper = q.spawn('threads-go-spawn', binary, '--release-cpus', go_path)
            q.wait('threads-go-wait', helper, expected_status=0)

        released = q.gate('threads-go-file', release)
        if released:
            def wait():
                nonlocal reaped
                waited = q.wait('kmod_threads-wait', pid, expected_status=None)
                reaped = True
                q.check('kmod_threads-wait-exit', waited['status'] == 0, waited)
            q.gate('threads-wait', wait)
        rows = [item for item in common.objects(q.logs('threads-results'))
                if item.get('fixture') == 'kmod_threads' and item.get('linux_pid') == pid]
        for check in THREAD_CHECKS:
            def inspect(check=check):
                found = [item for item in rows if item.get('check') == check]
                q.check('threads-' + check + '-present', bool(found),
                        {'records': rows, 'released': released}, blocked=True)
                item = found[-1]
                q.emit(dict(kind='fixture-marker', step='threads-' + check, details=item,
                            exit_status=item.get('exit_status'), timed_out=item.get('timed_out')))
                q.check('threads-' + check, field(q, check, item, 'ok', bool), item,
                        blocked=item.get('blocked') is True)
                if check == 'cross_cpu_futex':
                    q.check('threads-affinity-established', pinned, blocked=True)
                    cpu_a = field(q, check, item, 'cpu_a')
                    cpu_b = field(q, check, item, 'cpu_b')
                    q.check('threads-cross-cpu', cpu_a >= 0 and cpu_b >= 0 and cpu_a != cpu_b, item)
                    # Since fbe2bcdb the guest reports the host's CPU count and getcpu/sched_getcpu name the host CPU a thread runs on (it used to be ONE Linux CPU, so this gate
                    # demanded 0 and 0): the Linux view of each pinned thread must be the physical CPU it was pinned to, and the two must differ.
                    q.check('threads-linux-cpu-view', field(q, check, item, 'linux_cpu_a') == cpu_a
                            and field(q, check, item, 'linux_cpu_b') == cpu_b
                            and field(q, check, item, 'linux_cpu_a') != field(q, check, item, 'linux_cpu_b'), item)
                    q.check('threads-physical-user-parallel', field(q, check, item, 'user_parallel', bool), item)
            q.gate('threads-' + check, inspect)

        def summary():
            found = [item for item in rows if item.get('event') == 'selftest']
            q.check('threads-summary-present', bool(found), rows, blocked=True)
            item = found[-1]
            q.check('threads-summary-status', field(q, 'threads-summary', item, 'exit_status') == 0
                    and field(q, 'threads-summary', item, 'timed_out', bool) is False, item)
        q.gate('threads-summary', summary)
    finally:
        if not reaped:
            q.gate('threads-cleanup', lambda: q.terminate('threads-cleanup', pid))


def signal_frame(q):
    simple_fixture(q, 'linux_signal_frame')
    await_marker(q, 'linux-signal-frame-selftest', lambda item:
                 item.get('fixture') == 'linux_signal_frame' and item.get('event') == 'selftest')


def signals(q):
    pid = q.spawn('signal-wait-spawn', q.fixture_dir_linux + '/kmod_threads-linux', '--signal-wait')
    reaped = False
    try:
        await_marker(q, 'signal-wait-ready', lambda item:
                     item.get('fixture') == 'kmod_threads' and item.get('event') == 'ready'
                     and item.get('linux_pid') == pid)
        endpoint = q.endpoint('signal-wait-endpoint', pid)
        bsd_pid = field(q, 'signal-wait-endpoint', endpoint, 'bsd_pid')
        q.check('signal-wait-bsd-pid', bsd_pid > 1, endpoint)
        q.gate('live-endpoint-inspection', lambda: q.inspect_endpoint('live-endpoint-inspection', endpoint))
        live = tasks(q, 'live-tasks')
        members = [entry for entry in live if entry['linux_tgid'] == pid]
        q.check('live-endpoint', bool(members) and any(entry['bsd_pid'] == bsd_pid for entry in members), members)
        bsd_pids = sorted({entry['bsd_pid'] for entry in members})

        def term():
            q.run('freebsd-sigterm', '/bin/kill -TERM ' + str(bsd_pid))
            await_marker(q, 'linux-term-handler', lambda item:
                         item.get('fixture') == 'kmod_threads' and item.get('event') == 'sigterm'
                         and item.get('linux_pid') == pid)
        q.gate('linux-term-handler', term)

        def kill():
            nonlocal reaped
            q.run('freebsd-sigkill', '/bin/kill -9 ' + str(bsd_pid))
            waited = q.wait('sigkill-wait', pid, expected_status=None)
            reaped = True
            q.check('sigkill-wait', waited['status'] == 9, waited)
        q.gate('sigkill-wait', kill)
        if not reaped:
            q.gate('signal-wait-cleanup', lambda: q.terminate('signal-wait-cleanup', pid))
            reaped = True

        def linux_gone():
            after = tasks(q, 'post-kill-tasks')
            remaining = [entry for entry in after if entry['linux_tgid'] == pid
                         or entry['linux_pid'] == pid or entry['bsd_pid'] in bsd_pids]
            census = q.snapshot('post-kill-linux-census', kind='core')
            user_tasks = field(q, 'post-kill-linux-census', census, 'linux_user_tasks')
            core_owned = field(q, 'post-kill-linux-census', census, 'proc_core_owned_tasks')
            orphans = field(q, 'post-kill-linux-census', census, 'linux_orphan_tasks')
            q.check('zero-linux-tasks', not remaining and user_tasks == core_owned and orphans == 0,
                    {'remaining_endpoints': remaining, 'linux_census': census})
        q.gate('zero-linux-tasks', linux_gone)

        def bsd_gone():
            process = q.run('post-kill-ps', '/bin/ps -ax -o pid= -o lwp=')
            stdout = field(q, 'post-kill-ps', process, 'stdout', str)
            rows = [line.split() for line in stdout.splitlines() if line.strip()]
            q.check('post-kill-ps-schema', bool(rows) and
                    all(len(row) == 2 and all(value.isdigit() for value in row) for row in rows),
                    stdout, blocked=True)
            q.check('zero-bsd-tasks', not any(int(row[0]) in bsd_pids for row in rows), stdout)
        q.gate('zero-bsd-tasks', bsd_gone)
        for native_pid in bsd_pids:
            def procstat_gone(native_pid=native_pid):
                result = q.run('post-kill-procstat-' + str(native_pid),
                               '/usr/bin/procstat -t ' + shlex.quote(str(native_pid)), required=False)
                output = field(q, 'post-kill-procstat', result, 'stdout', str)
                q.check('post-kill-procstat-capability-' + str(native_pid),
                        field(q, 'post-kill-procstat', result, 'exit_status') in (0, 1)
                        and field(q, 'post-kill-procstat', result, 'timed_out', bool) is False,
                        result, blocked=True)
                q.check('zero-procstat-' + str(native_pid),
                        not any(line.split() and line.split()[0] == str(native_pid)
                                for line in output.splitlines()), result)
            q.gate('zero-procstat-' + str(native_pid), procstat_gone)
    finally:
        if not reaped:
            q.gate('signal-wait-cleanup', lambda: q.terminate('signal-wait-cleanup', pid))


def qualify(q):
    q.gate('process_timer_abi', lambda: simple_fixture(q, 'process_timer_abi'))
    q.gate('kmod_threads', lambda: threads(q))
    q.gate('linux_signal_frame', lambda: signal_frame(q))
    q.gate('signal-lifecycle', lambda: signals(q))
    q.gate('no-helpers', lambda: q.assert_no_helpers('no-helpers'))


def main():
    planned = ['linux_signal_frame', 'process_timer_abi', 'kmod_threads',
                 'signal-wait-ready', 'live-endpoint', 'linux-term-handler',
                 'sigkill-wait', 'zero-linux-tasks', 'zero-bsd-tasks',
                 'linux-signal-frame-selftest', 'no-helpers']
    planned += ['threads-' + check for check in THREAD_CHECKS]
    q = common.Qualification('K3')
    q.planned = planned
    return q.execute(qualify)


if __name__ == '__main__':
    sys.exit(main())
