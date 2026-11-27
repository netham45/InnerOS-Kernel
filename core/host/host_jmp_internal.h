#ifndef LKL_HOST_JMP_INTERNAL_H
#define LKL_HOST_JMP_INTERNAL_H

#include "lkl_host.h"

/* Canonical host_jmp.S declarations, also used by the native unit witness. */
int host_setjmp(struct lkl_host_jb *jb) __attribute__((returns_twice));
void host_longjmp(struct lkl_host_jb *jb, int val) __attribute__((noreturn));

#endif
