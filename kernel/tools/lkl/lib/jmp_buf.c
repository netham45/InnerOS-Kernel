#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <setjmp.h>
#include <lkl_host.h>

/*
 * _setjmp/_longjmp, not setjmp/longjmp: BSD libc setjmp() saves and longjmp()
 * restores the signal mask, one sigprocmask system call each.  Every LKL jump
 * (thread_sched_jb, the external-user exit frame, the exit jump) is made and
 * taken on the same host thread with an unchanged signal mask, so there is
 * nothing to restore.
 */
void jmp_buf_set(struct lkl_jmp_buf *jmpb, void (*f)(void))
{
	if (!_setjmp(*((jmp_buf *)jmpb->buf)))
		f();
}

void jmp_buf_longjmp(struct lkl_jmp_buf *jmpb, int val)
{
	_longjmp(*((jmp_buf *)jmpb->buf), val);
}
