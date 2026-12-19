#!/usr/bin/env python3
"""Changed-only native priority delivery, PI races, fork, and direct wake."""
from itertools import permutations
from pathlib import Path

from _src import read_source


class Endpoint:
    def __init__(self, inherited=220, remote=True):
        self.remote = remote
        self.desired = inherited
        self.native = inherited
        self.notify = False
        self.irq_pending = False
        self.refs = 0
        self.generation = 1
        self.linked = True
        self.posts = 0
        self.applies = 0
        self.walks = 0     # entries into the core's endpoint table (proc_lock + walk)
    def publish(self, guest):
        if guest != self.desired:
            self.desired = guest
            self.notify = True
            if not self.irq_pending:
                self.irq_pending = True
                self.refs += 1

    def apply(self, generation=1, caller=False):
        # Resolve (handle, generation) under the endpoint table lock.
        # FreeBSD additionally pins td with tdfind. PS5 can only safely
        # dereference and update its own native thread.
        self.walks += 1
        if ((self.remote or caller) and self.linked and
                generation == self.generation and self.native != self.desired):
            self.native = self.desired
            self.applies += 1

    def unlink(self):
        self.linked = False

    def irq(self):
        if self.irq_pending:
            self.irq_pending = False
            self.apply()
            self.refs -= 1

    def wake_direct(self):
        # lkl_thread_wake_blocked: only a host that can change another
        # thread's native priority (FreeBSD) is asked, before sem_up.  The
        # PS5 setter would walk the table and return 0, so it is skipped and
        # the target applies the pending change itself on return to user.
        if self.remote:
            self.apply()
            assert self.native == self.desired
        self.posts += 1

    def return_to_user(self):
        if self.notify:
            self.notify = False
            self.apply(caller=True)


def check_source():
    root = Path(__file__).resolve().parents[1]
    threads = read_source(root, 'kernel/arch/lkl/kernel/threads.c')
    wake = threads.split('void lkl_thread_wake_blocked(', 1)[1].split('\n}', 1)[0]
    assert wake.index('lkl_sched_host_priority_apply(p)') < wake.index('lkl_ops->sem_up(')
    assert wake.index('if (lkl_host_priority_remote())') < wake.index('lkl_sched_host_priority_apply(p)')
    remote = threads.split('static inline bool lkl_host_priority_remote(', 1)[1].split('\n}', 1)[0]
    assert 'lkl_smp_ops.thread_priority_remote' in remote and 'READ_ONCE(*remote)' in remote
    hostops = read_source(root, 'core/host/host_ops.c')
    assert '.thread_priority_remote = &lkl_host_pri_remote' in hostops
    hostc = read_source(root, 'core/host/host.c')
    assert hostc.index('lkl_host_pri_remote = 1') > hostc.index('ki->reserved[0] != 0')
    assert 'lkl_host_pri_remote = 0' in read_source(root, 'core/target/ps5/ps5_pri.c')
    notify = threads.split('void lkl_sched_host_priority_changed(', 1)[1].split('\n}', 1)[0]
    assert notify.index('if (READ_ONCE(p->thread.host_priority.requested) == priority)') < notify.index('set_tsk_thread_flag(p, TIF_NOTIFY_RESUME)')
    assert 'irq_work_queue(&task_thread_info(p)->host_priority_work->work)' in notify
    assert notify.index('get_task_struct(p)') < notify.index('irq_work_queue(&task_thread_info(p)->host_priority_work->work)')
    irqwork = threads.split('static void lkl_sched_host_priority_irqwork(', 1)[1].split('\n}', 1)[0]
    assert irqwork.index('lkl_sched_host_priority_apply(p)') < irqwork.index('put_task_struct(p)')
    proc = read_source(root, 'core/proc/proc_core.c')
    delivery = proc.split('lkl_proc_guest_priority_apply(void *handle,', 1)[1].split('\n}', 1)[0]
    assert delivery.index('proc_lock()') < delivery.index('ep->handle_generation != generation') < delivery.index('lkl_host_pri_apply(ep->td, ep->bsd_tid,') < delivery.index('proc_unlock()')
    shutdown = proc.split('\nproc_fini_once(void)\n{', 1)[1].split('\n}', 1)[0]      # lkl_proc_fini() is the serializing wrapper since 7e277745f; the teardown body is proc_fini_once()
    assert shutdown.index('priority_open, 0') < shutdown.index('priority_inflight') < shutdown.index('proc_mtx_free(proc_g.lock)')
    assert delivery.index('priority_inflight, 1') < delivery.index('priority_open') < delivery.index('proc_lock()')
    assert delivery.index('proc_unlock()') < delivery.index('__atomic_sub_fetch(&priority_inflight')
    dead = read_source(root, 'core/vec/vec_dispatch.c')
    leave = dead.split('leave_dead(void *td)', 1)[1].split('\n}', 1)[0]
    assert leave.index('vec_ops->dead_exit(td, kt)') < leave.index('VI->exit1(td, 0, LKL_VEC_SIGKILL)')
    fork_init = threads.split('void lkl_sched_host_priority_init(', 1)[1].split('\n}', 1)[0]
    assert 'host_priority_handle, NULL' in fork_init
    alloc = threads.split('int lkl_sched_host_priority_alloc(', 1)[1].split('\n}', 1)[0]
    assert alloc.index('kzalloc(') < alloc.index('init_irq_work(') < alloc.index('host_priority_work = pw')
    register = read_source(root, 'kernel/arch/lkl/kernel/external_handles.inc')
    assert register.index('host_priority_generation,') < register.index('hash_add(external_handle_index')
    bind = register.split('static int external_task_bind_cpu_held(', 1)[1].split('\n}', 1)[0]
    assert bind.index('lkl_sched_host_priority_apply(handle->task)') < bind.index('return 0;')
    signal = read_source(root, 'kernel/arch/lkl/kernel/ext_user/signal.c')
    assert signal.index('resume_user_mode_work(') < signal.index('lkl_sched_host_priority_apply(current)')
    bsd = read_source(root, 'kmod/lkl_loader/lkl_tables.c')
    setter = bsd.split('native_guest_priority_apply(void *target, unsigned native_tid, int native_pid,', 1)[1].split('\n}', 1)[0]
    assert setter.index('tdfind(') < setter.index('td != target') < setter.index('thread_lock(td)') < setter.index('__atomic_load_n(&wanted->requested, __ATOMIC_ACQUIRE)') < setter.index('__atomic_store_n(&wanted->applied') < setter.rindex('PROC_UNLOCK(p)')
    ps5 = read_source(root, 'core/target/ps5/ps5_pri.c')
    setter = ps5.split('ps5_guest_priority_apply(void *td, lkl_u32 native_tid, lkl_s32 native_pid,', 1)[1].split('\n}', 1)[0]
    assert setter.index('td != lkl_host_curthread()') < setter.index('PS5_TD_TID') < setter.index('thread_lock_flags_(') < setter.index('__atomic_store_n(&wanted->applied')
    child = read_source(root, 'kernel/arch/lkl/kernel/ext_user/process.c')
    assert child.index('host_priority.requested, 0') < child.index('lkl_sched_host_priority_changed(task)')


def main():
    check_source()
    # No new native scheduler work, flag or kernel return cost for unchanged
    # ordinary syscalls.  Fork resets an inherited PI boost before its first
    # user return, regardless of the creator's native class.
    e = Endpoint()
    for _ in range(100):
        e.publish(220)
        e.return_to_user()
    assert e.applies == 0 and not e.notify and e.refs == 0
    e = Endpoint(inherited=101)
    e.desired = 0
    e.publish(220)  # sched_fork has removed parent's PI boost
    e.return_to_user()
    e.irq()
    assert (e.native, e.applies, e.refs) == (220, 1, 0)

    # Two PI mutations, a direct wake and return, plus an asynchronous IRQ
    # delivery to a busy user-mode owner.  Multiple mutations may coalesce
    # onto one task reference.  Native locking makes late deliveries read the
    # latest requested value, not a snapshot from before a competing update.
    count = 0
    for order in permutations(('boost', 'deboost', 'exit', 'wake', 'irq')):
        if order.index('deboost') < order.index('boost'):
            continue
        e = Endpoint()
        for action in order:
            if action == 'boost':
                e.publish(101)
            elif action == 'deboost':
                e.publish(220)
            elif action == 'exit':
                e.return_to_user()
            elif action == 'irq':
                e.irq()
            else:
                e.wake_direct()
        e.irq()
        e.return_to_user()
        assert e.native == e.desired == 220 and e.posts == 1 and e.refs == 0
        count += 1
    assert count == 60
    e = Endpoint()
    e.publish(101)
    e.irq()  # PI on a detached owner which never enters Linux again
    assert e.native == 101 and e.refs == 0
    # PS5 cannot pin remote td: no update from IRQ or direct wake; the
    # target applies the latest PI value before returning to user mode.
    e = Endpoint(remote=False)
    e.publish(101)
    e.irq()
    walks = e.walks
    e.wake_direct()
    assert e.walks == walks, 'the PS5 waker must not take proc_lock and walk the endpoints'
    assert e.native == 220 and e.posts == 1
    e.return_to_user()
    assert e.native == 101
    # A delayed PI worker holds a Linux task reference but NEVER a native td.
    # Both orderings against EXIT/DEAD are safe: either it applies while the
    # endpoint is locked and alive, or the lookup fails after unlink.
    for setter_first in (False, True):
        e = Endpoint()
        e.publish(101)
        if setter_first:
            e.irq()
            assert e.native == 101
        e.unlink()
        e.irq()
        assert e.refs == 0
        old_applies = e.applies
        e.generation = 2    # native td/handle address recycled
        e.linked = True
        e.apply(generation=1)
        assert e.applies == old_applies
    e = Endpoint()
    e.publish(101)
    e.unlink()            # DEAD before irq-work delivery
    e.irq()
    assert e.native == 220 and e.refs == 0
    print(f'ok native priority changed-only, fork and {count} PI/direct-wake/IRQ interleavings')


if __name__ == '__main__':
    main()
