#!/usr/bin/env python3
"""Compile the real uaccess diagnostic guard with a tiny host-only task model.

The protected raw read uses address 0x1000: any guard regression actually
attempts the invalid read and fails the process, rather than merely checking
source strings. The native bound-external-task predicate is exercised.
"""
import json
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]


def function_block(source, signature):
    start = source.index(signature)
    opening = source.index('{', start)
    depth = 1
    end = opening + 1
    while depth:
        depth += (source[end] == '{') - (source[end] == '}')
        end += 1
    return source[start:end]


def main():
    source = (ROOT / 'kernel/arch/lkl/kernel/ext_user/uaccess.c').read_text()
    route = function_block(source, 'static enum lkl_uaccess_route lkl_ext_user_uaccess_route(void)')
    guard = function_block(source, 'bool lkl_ext_user_raw_pointer_forbidden(void)')
    policy = ROOT / 'kernel/arch/lkl/kernel/ext_user/uaccess_policy.h'
    model = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
struct mm_struct { bool managed; };
struct thread { void *ext_user_task; int ext_user_uaccess; int lkl_hostcall; };
struct task { struct mm_struct *mm; struct thread thread; } task;
struct mm_struct init_mm;
#define current (&task)
static unsigned long lkl_raw_pointer_rejections;
static bool lkl_ext_user_mm_managed(struct mm_struct *mm) { return mm && mm->managed; }
static bool lkl_ext_user_active(void) { return task.thread.ext_user_task != NULL; }
#include "''' + str(policy) + r'''"
'''
    exercise = r'''
static unsigned raw_reads;
static int guarded_raw_read(const volatile int *pointer)
{
    if (lkl_ext_user_raw_pointer_forbidden()) return -14;
    ++raw_reads;
    return *pointer;
}
int main(void)
{
    struct mm_struct managed = {true}, unmanaged = {false};
    int kernel_buffer = 73;
    void *bound = (void *)(uintptr_t)1;
    /* the one denied case: an UNBOUND, non-host-call task with a user mm that lacks the ext_user context (never raw, -EFAULT) */
    task.mm = &unmanaged;
    assert(guarded_raw_read((const volatile int *)(uintptr_t)0x1000) == -14);
    assert(raw_reads == 0 && lkl_raw_pointer_rejections == 1);
    /* an unbound task with a MANAGED user mm goes through the Linux MM route: the raw guard does not fire */
    task.mm = &managed;
    assert(guarded_raw_read(&kernel_buffer) == 73);
    assert(raw_reads == 1 && lkl_raw_pointer_rejections == 1);
    /* endpoint-bound task, io_thread marker: MM route, whatever the mm */
    task.mm = &unmanaged;
    task.thread.ext_user_task = bound;
    assert(guarded_raw_read(&kernel_buffer) == 73);
    task.thread.ext_user_task = NULL;
    task.thread.ext_user_uaccess = 1;
    assert(guarded_raw_read(&kernel_buffer) == 73);
    task.thread.ext_user_uaccess = 0;
    /* inside lkl_syscall (host call): kernel pointers by the ABI even on a shared user mm */
    task.thread.lkl_hostcall = 1;
    assert(guarded_raw_read(&kernel_buffer) == 73);
    task.mm = &managed;
    assert(guarded_raw_read(&kernel_buffer) == 73);
    task.thread.lkl_hostcall = 0;
    /* no user mm (kernel thread / init_mm): kernel pointers */
    task.mm = NULL;
    assert(guarded_raw_read(&kernel_buffer) == 73);
    task.mm = &init_mm;
    assert(guarded_raw_read(&kernel_buffer) == 73);
    assert(raw_reads == 7 && lkl_raw_pointer_rejections == 1);
    puts("raw-pointer-guard: 12 checks");
    return 0;
}
'''
    with tempfile.TemporaryDirectory(prefix='lkl-raw-guard-') as tmp:
        cfile = Path(tmp) / 'guard.c'
        cfile.write_text(model + route + '\n' + guard + exercise)
        for kernel in (True,):
            exe = Path(tmp) / ('kernel' if kernel else 'userspace')
            command = [os.environ.get('CC', 'cc'), '-std=c11', '-O2', '-Wall', '-Wextra', '-Werror']
            if kernel:
                command.append('-DCONFIG_LKL_HOST_FREEBSD_KERNEL=1')
            command += [str(cfile), '-o', str(exe)]
            for phase, invocation in (('compile', command), ('run', [str(exe)])):
                result = subprocess.run(invocation, capture_output=True, text=True, check=False)
                print(json.dumps(dict(kernel_host=kernel, phase=phase, exit_status=result.returncode,
                                      timed_out=False, stdout=result.stdout, stderr=result.stderr)))
                if result.returncode:
                    return result.returncode
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
