#!/usr/bin/env python3
"""Regression guard: CLONE_CHILD_SETTID writes the child's tid as the CHILD sees it (its own pid namespace), not the init-namespace number.

A process in a pid namespace (flatpak, bwrap, Steam's runtime) that forks with a raw clone(CLONE_CHILD_SETTID) (Chromium's zygote, Firefox's sandbox launcher) gets the number glibc caches as the thread's tid
from that word.  The core wrote task_pid_nr(child), the init-namespace pid, so the cached tid differed from the child's gettid(), the browsers' seccomp SIGSYS handlers refused
sched_getparam(cached tid) ("seccomp-bpf failure in syscall nr=0x8f") and every browser child on Bazzite crashed (2026-12-19; it was latent since the first import of the external task code).

This host test pins the source of the fix (kernel/arch/lkl/kernel/external_process.inc, lkl_external_task_commit_cpu_held), checks that the CLONE_PARENT_SETTID value stays the parent-namespace view, and
that the VM scenario scripts/core-pidns.py (which runs the real guest kernel: *child_tidptr must equal gettid() inside `unshare -pf`) is still wired to compare exactly that.  Mutants: the old line
(task_pid_nr), the parent view (task_pid_vnr) and a deleted check each make it fail.
"""
from pathlib import Path
import re
import sys

ROOT = Path(__file__).resolve().parents[1]
SRC = ROOT / 'kernel/arch/lkl/kernel/external_process.inc'
VM = ROOT / 'scripts/core-pidns.py'


def settid_block(text):
    """The CLONE_CHILD_SETTID write of lkl_external_task_commit_cpu_held."""
    fn = text[text.index('int lkl_external_task_commit_cpu_held('):]
    fn = fn[:fn.index('\n}\n')]
    start = fn.index('if (handle->clone_flags & CLONE_CHILD_SETTID)')
    return fn[start:fn.index('handle->task->set_child_tid = NULL;', start)]


def child_value_ok(block):
    """The value written is the child's own-namespace tid; the init-namespace number is never used."""
    return (re.search(r'task_pid_nr_ns\(\s*handle->task,\s*task_active_pid_ns\(handle->task\)\s*\)', block) is not None
            and 'task_pid_nr(handle->task)' not in block and 'task_pid_vnr(handle->task)' not in block)


def parent_value_ok(text):
    """CLONE_PARENT_SETTID (lkl_external_task_clone_tid): the child's pid as the PARENT sees it (current is switched to the parent first)."""
    fn = text[text.index('int lkl_external_task_clone_tid('):]
    fn = fn[:fn.index('\n}\n')]
    return 'switch_to_host_task(binding->task)' in fn and re.search(r'parent_address,\s*task_pid_vnr\(handle->task\)\)', fn) is not None


def vm_scenario_ok(text):
    return ('SIGCHLD | CLONE_CHILD_SETTID | CLONE_PARENT_SETTID' in text and 'unshare -pf --mount-proc /tmp/pn-ct' in text
            and "q.check('pn-pidns-child-tidptr', ctid == tid" in text and "q.check('pn-plain-child-tidptr', ctid == tid" in text)


def main():
    text, vm = SRC.read_text(), VM.read_text()
    block = settid_block(text)
    assert child_value_ok(block), 'CLONE_CHILD_SETTID must write task_pid_nr_ns(child, task_active_pid_ns(child)):\n' + block
    assert parent_value_ok(text), 'CLONE_PARENT_SETTID must stay the parent-namespace view (task_pid_vnr after switching to the parent)'
    assert vm_scenario_ok(vm), 'scripts/core-pidns.py must still compare *child_tidptr with gettid() in and out of a pid namespace'

    # mutants: each must be caught
    mutants = {
        'init-namespace pid (the bug)': block.replace('task_pid_nr_ns(handle->task,\n\t\t\t\t\t\t\t\ttask_active_pid_ns(handle->task))', 'task_pid_nr(handle->task)'),
        'parent view': re.sub(r'task_pid_nr_ns\(\s*handle->task,\s*task_active_pid_ns\(handle->task\)\s*\)', 'task_pid_vnr(handle->task)', block),
    }
    for name, mutant in mutants.items():
        assert mutant != block, 'mutant did not change the source: ' + name
        assert not child_value_ok(mutant), 'mutant survived: ' + name
    assert not vm_scenario_ok(vm.replace('ctid == tid', 'True')), 'mutant survived: VM scenario without the comparison'
    assert not vm_scenario_ok(vm.replace('unshare -pf', 'true')), 'mutant survived: VM scenario without the namespace'
    print('external_child_tid_ns_host: passed')


if __name__ == '__main__':
    sys.exit(main())
