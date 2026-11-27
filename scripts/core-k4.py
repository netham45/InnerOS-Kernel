#!/usr/bin/env python3
"""Qualify K4 native process provenance, exec, revocation and the M5 gate."""
import importlib.util
from pathlib import Path
import sys
import time

_spec = importlib.util.spec_from_file_location('core_k2', Path(__file__).with_name('core-k2.py'))
common = importlib.util.module_from_spec(_spec)
sys.modules[_spec.name] = common
_spec.loader.exec_module(common)




def field(q, step, value, key, kind=int):
    q.check(step + '-schema-' + key,
            isinstance(value, dict) and key in value and type(value[key]) is kind,
            details={'required': key, 'record': value}, blocked=True)
    return value[key]


def marker(q, step, fixture, check, predicate=None, timeout=90, records=None):
    q.attempted.add(step)
    deadline = time.monotonic() + timeout
    while True:
        text = q.logs(step + '-logs') if records is None else ''
        values = common.objects(text) if records is None else records
        found = [item for item in values
                 if item.get('fixture') == fixture and item.get('check') == check
                 and (predicate is None or predicate(item))]
        if found:
            item = found[-1]
            ok = q.gate(step + '-ok', lambda: q.check(step + '-ok',
                       field(q, step, item, 'ok', bool), item))
            not_timed_out = True
            if 'timed_out' in item:
                not_timed_out = q.gate(step + '-not-timed-out', lambda: q.check(
                               step + '-not-timed-out', item['timed_out'] is False, item))
            if ok and not_timed_out:
                q.check(step, True, details=item)
            return item
        if records is not None or time.monotonic() >= deadline:
            q.check(step, False, details={'required': {'fixture': fixture, 'check': check},
                                        'console': text, 'records': records}, blocked=True)
        time.sleep(0.2)


def endpoint(q, step, pid):
    value = q.endpoint(step, pid)
    for key in ('linux_pid', 'bsd_pid', 'mm_id', 'initial_resident_pages',
                'exec_generation', 'vmspace_id'):
        field(q, step, value, key)
    field(q, step, value, 'comm', str)
    q.check(step + '-identity', value['linux_pid'] == pid and value['bsd_pid'] > 1,
            details=value)
    q.gate(step + '-procstat', lambda: q.inspect_endpoint(step + '-procstat', value))
    return value


def result(q, step, fixture, records=None):
    item = marker(q, step, fixture, 'result', records=records)
    q.check(step + '-success', field(q, step, item, 'ok', bool), details=item)
    q.check(step + '-status', field(q, step, item, 'exit_status') == 0
            and field(q, step, item, 'timed_out', bool) is False, details=item)
    return item


def lifecycle(q):
    pid = q.spawn('ext-user-lifecycle-spawn', q.fixture_dir_linux + '/ext_user_lifecycle-linux',
                  q.fixture_dir_linux + '/hello-linux')
    q.wait('ext-user-lifecycle-wait', pid, expected_status=0)
    q.check('ext-user-lifecycle', True)


def provenance(q):
    before = q.snapshot('fork-core-before', kind='core')
    before_forks = field(q, 'fork-core-before', before, 'proc_fork1_calls')
    q.gate('fork-parent-before', lambda: q.check('fork-parent-before',
           field(q, 'fork-core-before', before, 'proc_fork1_wrong_parent') == 0, before))
    parent = q.spawn('provenance-spawn', q.fixture_dir_linux + '/kmod_fork_provenance-linux',
                     '--hold-seconds', '30')
    reaped = False
    try:
        setup = marker(q, 'parent-setup', 'kmod_fork_provenance', 'parent_setup',
                       lambda item: item.get('linux_pid') == parent)
        for key in ('fs_base', 'linux_fd', 'mapping', 'mapping_size'):
            q.gate('parent-setup-schema-' + key, lambda key=key: q.check(
                   'parent-setup-schema-' + key, key in setup, setup, blocked=True))
        marker(q, 'parent-before-fork', 'kmod_fork_provenance', 'beforefork',
               lambda item: item.get('linux_pid') == parent)
        endpoint(q, 'parent-provenance', parent)
        child_ready = marker(q, 'child-ready', 'kmod_fork_provenance', 'child',
                             lambda item: item.get('parent_linux_pid') == parent)
        child_pid = field(q, 'child-ready', child_ready, 'linux_pid')
        child = endpoint(q, 'fork-child', child_pid)
        q.gate('fork-child-provenance', lambda: q.check('fork-child-provenance', child_pid != parent, child))
        q.gate('fork-child-initial-empty', lambda: q.check(
               'fork-child-initial-empty', child['initial_resident_pages'] == 0, child))
        marker(q, 'child-before-exec', 'kmod_fork_provenance', 'beforeexec',
               lambda item: item.get('linux_pid') == child_pid)
        pre_exec = endpoint(q, 'before-exec', child_pid)
        sibling = marker(q, 'exec-with-threads', 'kmod_fork_provenance', 'exec_with_threads',
                         lambda item: item.get('linux_pid') == child_pid)
        sibling_tid = field(q, 'exec-with-threads', sibling, 'sibling_linux_tid')
        marker(q, 'child-after-exec', 'kmod_fork_provenance', 'afterexec',
               lambda item: item.get('linux_pid') == child_pid)
        post_exec = endpoint(q, 'after-exec', child_pid)
        exec_tasks = field(q, 'exec-tasks', q.snapshot('exec-tasks'), 'entries', list)
        child_threads = [entry for entry in exec_tasks if entry.get('linux_tgid') == child_pid]
        q.gate('exec-sibling-retirement', lambda: q.check('exec-sibling-retirement',
               len(child_threads) == 1 and not any(entry.get('linux_pid') == sibling_tid for entry in exec_tasks),
               {'sibling_linux_tid': sibling_tid, 'tasks': exec_tasks}))
        q.gate('exec-in-place', lambda: q.check('exec-in-place',
               pre_exec['bsd_pid'] == post_exec['bsd_pid']
               and pre_exec['linux_pid'] == post_exec['linux_pid']
               and pre_exec['vmspace_id'] != post_exec['vmspace_id']
               and pre_exec['mm_id'] != post_exec['mm_id']
               and post_exec['exec_generation'] > pre_exec['exec_generation']
               and pre_exec['comm'] != post_exec['comm'], {'before': pre_exec, 'after': post_exec}))

        def wait():
            nonlocal reaped
            waited = q.wait('provenance-wait', parent, expected_status=None)
            reaped = True
            q.check('provenance-wait-exit', waited['status'] == 0, waited)
        q.gate('provenance-wait', wait)
        records = common.objects(q.logs('provenance-observations'))
        for check, step in [('fork_cow_isolation', 'fork-cow-isolation'),
                            ('vfork_isolation', 'vfork-isolation'),
                            ('clone_vm_isolation', 'clone-vm-isolation'),
                            ('exec_image_reset', 'exec-image-reset')]:
            def inspect(check=check, step=step):
                item = marker(q, step, 'kmod_fork_provenance', check, records=records)
                if check == 'exec_image_reset':
                    q.check(step + '-mapping-and-tls', field(q, step, item, 'old_mapping_gone', bool)
                            and field(q, step, item, 'fresh_tls', bool), item)
            q.gate(step, inspect)
        q.gate('provenance-result', lambda: result(q, 'provenance-result', 'kmod_fork_provenance', records))
        after = q.snapshot('fork-core-after', kind='core')
        q.gate('fork-parent-counter', lambda: q.check('fork-parent-counter',
               field(q, 'fork-core-after', after, 'proc_fork1_wrong_parent') == 0
               and field(q, 'fork-core-after', after, 'proc_fork1_calls') > before_forks,
               {'before': before, 'after': after}))
    finally:
        if not reaped:
            q.gate('provenance-cleanup', lambda: q.terminate('provenance-cleanup', parent))


def reaping(q):
    pid = q.spawn('reap-spawn', q.fixture_dir_linux + '/reap_exit-linux')
    reaped = False
    try:
        def wait():
            nonlocal reaped
            waited = q.wait('reap-wait', pid, expected_status=None)
            reaped = True
            q.check('reap-wait-exit', waited['status'] == 0, waited)
        q.gate('reap-wait', wait)
        records = common.objects(q.logs('reap-observations'))
        rows = [item for item in records if item.get('fixture') == 'reap_exit' and item.get('check') == 'fork_wait']
        q.gate('reap-markers-schema', lambda: q.check('reap-markers-schema', len(rows) == 200, rows, blocked=True))
        iterations = []
        for index, item in enumerate(rows):
            def inspect(item=item):
                iteration = field(q, 'reap', item, 'iteration')
                iterations.append(iteration)
                q.check('reap-cycle-evidence-' + str(iteration), field(q, 'reap', item, 'ok', bool)
                        and field(q, 'reap', item, 'child_linux_pid') > 1
                        and field(q, 'reap', item, 'expected_exit_status') == (iteration * 37 + 11) & 255, item)
                q.check('reap-cycle-' + str(iteration),
                        field(q, 'reap', item, 'exit_status') == field(q, 'reap', item, 'expected_exit_status')
                        and field(q, 'reap', item, 'timed_out', bool) is False, item)
            q.gate('reap-observation-' + str(index), inspect)
        q.gate('reap-200', lambda: q.check('reap-200', set(iterations) == set(range(200)), iterations))

        def no_children():
            item = marker(q, 'reap-no-children', 'reap_exit', 'no_children', records=records)
            q.check('reap-completed', field(q, 'reap-no-children', item, 'completed') == 200, item)
        q.gate('reap-no-children', no_children)
        q.gate('reap-result', lambda: result(q, 'reap-result', 'reap_exit', records))
    finally:
        if not reaped:
            q.gate('reap-cleanup', lambda: q.terminate('reap-cleanup', pid))


def revocation(q):
    pid = q.spawn('revoke-spawn', q.fixture_dir_linux + '/kmod_mm_revoke-linux')
    reaped = False
    try:
        def wait():
            nonlocal reaped
            waited = q.wait('revoke-wait', pid, expected_status=None)
            reaped = True
            q.check('revoke-wait-exit', waited['status'] == 0, waited)
        q.gate('revoke-wait', wait)
        records = common.objects(q.logs('revoke-observations'))
        for check in ('munmap', 'mprotect_read', 'map_fixed', 'cow_break'):
            for mutator in ('sibling', 'vfork'):
                step = 'revoke-' + check + '-' + mutator
                def inspect(check=check, mutator=mutator, step=step):
                    item = marker(q, step, 'kmod_mm_revoke', check,
                                  lambda item: item.get('mutator') == mutator, records=records)
                    q.check(step + '-mutation', field(q, step, item, 'mutation_result') == 0
                            and field(q, step, item, 'iterations') > 0
                            and field(q, step, item, 'timed_out', bool) is False, item)
                q.gate(step, inspect)
        for check, step in [('map_shared_coherence', 'map-shared-coherence'),
                            ('sigbus_after_truncate', 'sigbus-after-truncate')]:
            def inspect(check=check, step=step):
                item = marker(q, step, 'kmod_mm_revoke', check, records=records)
                if check == 'sigbus_after_truncate':
                    q.check(step + '-both-projectors', field(q, step, item, 'parent_sigbus', bool)
                            and field(q, step, item, 'child_sigbus', bool), item)
            q.gate(step, inspect)
        q.gate('revoke-result', lambda: result(q, 'revoke-result', 'kmod_mm_revoke', records))
    finally:
        if not reaped:
            q.gate('revoke-cleanup', lambda: q.terminate('revoke-cleanup', pid))


def dirty_tracking(q):
    pid = q.spawn('dirty-spawn', q.fixture_dir_linux + '/kmod_mm_dirty-linux', '/mnt')
    reaped = False
    try:
        def wait():
            nonlocal reaped
            waited = q.wait('dirty-wait', pid, expected_status=None)
            reaped = True
            q.check('dirty-wait-exit', waited['status'] == 0, waited)
        q.gate('dirty-wait', wait)
        records = common.objects(q.logs('dirty-observations'))
        for check in ('writeback_redirty', 'read_then_write'):
            step = 'dirty-' + check
            q.gate(step, lambda check=check, step=step: marker(
                   q, step, 'kmod_mm_dirty', check, records=records))
        q.gate('dirty-result', lambda: result(q, 'dirty-result', 'kmod_mm_dirty', records))
    finally:
        if not reaped:
            q.gate('dirty-cleanup', lambda: q.terminate('dirty-cleanup', pid))


def m5(q):
    token = 'core-k4-' + str(time.time_ns())
    shared_path = q.fixture_dir_linux.rsplit('/', 1)[0] + '/' + token
    binary = q.fixture_dir_linux + '/kmod_fork_provenance-linux'
    processes = {}
    reaped = set()
    try:
        for role in ('writer', 'reader'):
            processes[role] = q.spawn('m5-' + role + '-spawn', binary,
                                     '--m5', role, shared_path, token, '--hold-seconds', '30')
        writer, reader = processes['writer'], processes['reader']
        q.gate('m5-independent-endpoints', lambda: q.check('m5-independent-endpoints',
               writer != reader, processes))
        endpoints = []
        ready_records = []
        for role, pid in processes.items():
            ready = marker(q, 'm5-' + role + '-ready', 'kmod_fork_provenance', 'm5_ready',
                           lambda item, role=role, pid=pid: item.get('role') == role
                           and item.get('linux_pid') == pid, timeout=25)
            ready_records.append(ready)
            q.gate('m5-' + role + '-held', lambda ready=ready, role=role: q.check('m5-' + role + '-held',
                   field(q, 'm5-ready', ready, 'hold_seconds') == 30
                   and field(q, 'm5-ready', ready, 'fd') == 123, ready))
            endpoints.append(q.endpoint('m5-' + role + '-endpoint', pid))
        mm_ids = [field(q, 'm5', entry, 'mm_id') for entry in endpoints]
        q.gate('m5-separate-mm', lambda: q.check('m5-separate-mm',
               mm_ids[0] != 0 and mm_ids[1] != 0 and mm_ids[0] != mm_ids[1], endpoints))
        files_ids = [field(q, 'm5', entry, 'files_id') for entry in endpoints]
        q.gate('m5-separate-files', lambda: q.check('m5-separate-files',
               files_ids[0] != 0 and files_ids[1] != 0 and files_ids[0] != files_ids[1], endpoints))
        root_ids = [field(q, 'm5', entry, 'root_sb_id') for entry in endpoints]
        q.gate('m5-same-filesystem', lambda: q.check('m5-same-filesystem',
               root_ids[0] != 0 and root_ids[0] == root_ids[1], endpoints))
        native_pids = [field(q, 'm5', entry, 'bsd_pid') for entry in endpoints]
        q.gate('m5-separate-native-endpoints', lambda: q.check('m5-separate-native-endpoints',
               native_pids[0] > 1 and native_pids[1] > 1 and native_pids[0] != native_pids[1], endpoints))
        q.gate('m5-matching-private-address', lambda: q.check('m5-matching-private-address',
               field(q, 'm5', ready_records[0], 'private_address')
               == field(q, 'm5', ready_records[1], 'private_address'), ready_records))
        for role, pid in processes.items():
            def wait(role=role, pid=pid):
                waited = q.wait('m5-' + role + '-wait', pid, expected_status=None)
                reaped.add(role)
                q.check('m5-' + role + '-wait-exit', waited['status'] == 0, waited)
            q.gate('m5-' + role + '-wait', wait)
        records = common.objects(q.logs('m5-observations'))
        m5_results = []
        for role in processes:
            def inspect(role=role):
                item = marker(q, 'm5-' + role, 'kmod_fork_provenance', 'm5',
                              lambda item: item.get('role') == role, records=records)
                m5_results.append(item)
                for key in ('ok', 'separate_mm', 'separate_fd_tables'):
                    q.gate('m5-' + role + '-' + key, lambda key=key: q.check(
                           'm5-' + role + '-' + key, field(q, 'm5-' + role, item, key, bool), item))
                q.check('m5-' + role + '-status', field(q, 'm5-' + role, item, 'exit_status') == 0
                        and field(q, 'm5-' + role, item, 'timed_out', bool) is False, item)
            q.gate('m5-' + role, inspect)
        q.gate('m5-shared-filesystem-coherence', lambda: q.check('m5-shared-filesystem-coherence',
               len(m5_results) == 2 and all(item.get('ok') is True for item in m5_results),
               {'shared_linux_path': shared_path, 'token': token, 'results': m5_results}))
    finally:
        for role, pid in processes.items():
            if role not in reaped:
                q.gate('m5-' + role + '-cleanup', lambda role=role, pid=pid:
                       q.terminate('m5-' + role + '-cleanup', pid))


def qualify(q):
    for name, action in [('ext-user-lifecycle', lifecycle), ('provenance', provenance),
                         ('reaping', reaping), ('revocation', revocation),
                         ('dirty-tracking', dirty_tracking), ('m5', m5)]:
        q.gate(name, lambda action=action: action(q))
    q.gate('no-helpers', lambda: q.assert_no_helpers('no-helpers'))


def main():
    q = common.Qualification('K4')
    q.planned = ['ext-user-lifecycle', 'parent-setup', 'fork-child-provenance',
                 'fork-child-initial-empty', 'exec-in-place', 'fork-parent-counter',
                 'fork-cow-isolation', 'vfork-isolation', 'clone-vm-isolation',
                 'exec-image-reset', 'provenance-result', 'reap-200',
                 'reap-no-children', 'reap-result', 'revoke-munmap-sibling',
                 'revoke-munmap-vfork', 'revoke-mprotect_read-sibling',
                 'revoke-mprotect_read-vfork', 'revoke-map_fixed-sibling',
                 'revoke-map_fixed-vfork', 'revoke-cow_break-sibling',
                 'revoke-cow_break-vfork', 'dirty-writeback_redirty', 'dirty-read_then_write', 'dirty-result', 'map-shared-coherence',
                 'sigbus-after-truncate', 'revoke-result', 'm5-independent-endpoints',
                 'm5-separate-mm', 'm5-separate-files', 'm5-same-filesystem', 'm5-writer', 'm5-reader',
                 'm5-shared-filesystem-coherence', 'exec-sibling-retirement', 'no-helpers']
    return q.execute(qualify)


if __name__ == '__main__':
    sys.exit(main())
